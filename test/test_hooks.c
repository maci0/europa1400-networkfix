/*
 * test_hooks.c: Integration tests for the NETWORKFIX_TEST build.
 *
 * Drives the real code from src/hooks.c (hook_recv/hook_send retry logic,
 * hook_srv_gameStreamReader clamping, ServerPath parsing and path-safety
 * helpers), the pattern matcher and prologue validation from
 * src/pattern_matcher.c, SHA256 hashing from src/sha256.c, and the
 * known_versions table from src/versions.c. Uses scripted mocks plus
 * optional real server*.dll fixtures from the repo root; runs under Wine
 * without a running game or MinHook trampolines.
 */

#define WIN32_LEAN_AND_MEAN
#include "hooks.h"
#include "logging.h"
#include "pattern_matcher.h"
#include "sha256.h"
#include "versions.h"
#include <psapi.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>

/* Test seams: hooks.h (NETWORKFIX_TEST block) declares the hooks.c globals
 * and internals, pattern_matcher.h declares the pattern matcher internals;
 * both are compiler-verified against the definitions. */

/* main.c global referenced by hooks.c (get_server_path_from_ini). Tests never
 * touch that codepath, but the symbol must resolve at link time. */
HMODULE g_hModule = NULL;

/* Called from hooks.c under NETWORKFIX_TEST; prototypes here satisfy
 * -Wmissing-prototypes. */
void test_sleep(DWORD ms);
void test_pump_messages(void);

/* ---- Sleep counter (replaces Sleep() inside hook_send retry loop) ---- */
static int g_sleep_calls = 0;
// cppcheck-suppress unusedFunction
// Called from hooks.c via HOOK_SLEEP under NETWORKFIX_TEST; analyze runs the
// release configuration, so cppcheck never sees that call site.
void test_sleep(DWORD ms)
{
    (void)ms; // Retry delay is simulated; only the call count matters
    g_sleep_calls++;
}

/* ---- Message-pump counter (replaces PeekMessage pump inside retry loop) ---- */
static int g_pump_calls = 0;
// cppcheck-suppress unusedFunction
// Called from hooks.c via HOOK_PUMP_MESSAGES under NETWORKFIX_TEST; see above.
void test_pump_messages(void)
{
    g_pump_calls++;
}

/* ---- Scriptable recv mock ---- */
typedef struct
{
    int         block_count;  /* number of WSAEWOULDBLOCK errors before success */
    int         return_value; /* value to return on the success call */
    int         final_error;  /* non-zero -> on success call return SOCKET_ERROR + this WSA error */
    const char *payload;      /* data to copy into recv buffer on success (NULL = none) */
    int         call_count;
} recv_script;

static recv_script g_recv_script;

static int WSAAPI  mock_recv(SOCKET s, char *buf, int len, int flags)
{
    (void)s;
    (void)flags;
    g_recv_script.call_count++;

    if (g_recv_script.call_count <= g_recv_script.block_count)
    {
        WSASetLastError(WSAEWOULDBLOCK);
        return SOCKET_ERROR;
    }

    if (g_recv_script.final_error != 0)
    {
        WSASetLastError(g_recv_script.final_error);
        return SOCKET_ERROR;
    }

    if (g_recv_script.payload && len > 0)
    {
        int n = (int)strlen(g_recv_script.payload);
        if (n > len)
            n = len;
        memcpy(buf, g_recv_script.payload, n);
        return n;
    }

    return g_recv_script.return_value;
}

/* ---- Scriptable send mock ---- */
#define SEND_CAPTURE_SIZE 64
typedef struct
{
    int  chunk_size;  /* bytes to accept per successful send call (<=0 -> all remaining) */
    int  block_count; /* WSAEWOULDBLOCK errors before each successful chunk */
    int  abort_after; /* bytes after which to inject abort_error (-1 disabled) */
    int  abort_error; /* WSA error to inject (e.g. WSAECONNRESET) */
    int  zero_at;     /* total bytes after which to return 0 ("connection closed") (-1 disabled) */
    int  stall_after; /* total bytes after which every call is WSAEWOULDBLOCK (-1 disabled) */
    int  call_count;
    int  total_accepted;
    int  block_streak;                /* internal: blocks emitted in current streak */
    char captured[SEND_CAPTURE_SIZE]; /* concatenation of every byte handed to real_send */
    int  captured_len;
} send_script;

static send_script g_send_script;

static int WSAAPI  mock_send(SOCKET s, const char *buf, int len, int flags)
{
    (void)s;
    (void)flags;
    g_send_script.call_count++;

    if (g_send_script.block_streak < g_send_script.block_count)
    {
        g_send_script.block_streak++;
        WSASetLastError(WSAEWOULDBLOCK);
        return SOCKET_ERROR;
    }
    g_send_script.block_streak = 0;

    if (g_send_script.stall_after >= 0 && g_send_script.total_accepted >= g_send_script.stall_after)
    {
        /* Permanent stall: the peer stopped reading and the buffer never drains. */
        WSASetLastError(WSAEWOULDBLOCK);
        return SOCKET_ERROR;
    }

    if (g_send_script.abort_after >= 0 && g_send_script.total_accepted >= g_send_script.abort_after)
    {
        WSASetLastError(g_send_script.abort_error);
        return SOCKET_ERROR;
    }

    if (g_send_script.zero_at >= 0 && g_send_script.total_accepted >= g_send_script.zero_at)
    {
        return 0;
    }

    int chunk = g_send_script.chunk_size > 0 ? g_send_script.chunk_size : len;
    if (chunk > len)
        chunk = len;
    /* Capture the exact bytes the hook forwarded so tests can detect a retry
     * loop that resumes at the wrong offset (duplicated or dropped payload). */
    if (buf && chunk > 0 && g_send_script.captured_len + chunk <= SEND_CAPTURE_SIZE)
    {
        memcpy(g_send_script.captured + g_send_script.captured_len, buf, (size_t)chunk);
        g_send_script.captured_len += chunk;
    }
    g_send_script.total_accepted += chunk;
    return chunk;
}

/* ---- Helpers ---- */
static void reset_state(void);
static void open_null_log_once(void); /* defined with the rate-gate tests below */
static void reset_state(void)
{
    memset(&g_recv_script, 0, sizeof(g_recv_script));
    memset(&g_send_script, 0, sizeof(g_send_script));
    g_send_script.abort_after = -1;
    g_send_script.zero_at = -1;
    g_send_script.stall_after = -1;
    g_sleep_calls = 0;
    g_pump_calls = 0;
    real_recv = mock_recv;
    real_send = mock_send;
    /* Defensive: passthrough tests toggle this; a future test inserted between
     * them must not inherit a stale FALSE. */
    g_test_force_caller_server = TRUE;
    WSASetLastError(0);
}

static int g_failures = 0;
#define CHECK(cond, ...)                                                                           \
    do                                                                                             \
    {                                                                                              \
        if (!(cond))                                                                               \
        {                                                                                          \
            fprintf(stderr, "  FAIL %s:%d: " #cond "\n    ", __FILE__, __LINE__);                  \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

#define RUN(name)                                                                                  \
    do                                                                                             \
    {                                                                                              \
        printf("[test] %s\n", #name);                                                              \
        reset_state();                                                                             \
        name();                                                                                    \
    } while (0)

/* Asserts the mock received exactly the first `n` bytes of `msg`, in order. */
static void check_captured_bytes(const char *msg, int n)
{
    CHECK(g_send_script.captured_len == n, "expected %d bytes forwarded to winsock, got %d", n,
          g_send_script.captured_len);
    for (int i = 0; i < n && i < g_send_script.captured_len; i++)
    {
        CHECK(g_send_script.captured[i] == msg[i],
              "byte %d forwarded to winsock differs from payload (%02X != %02X)", i,
              (unsigned char)g_send_script.captured[i], (unsigned char)msg[i]);
    }
}

/* ---- Tests ---- */

/* recv: WSAEWOULDBLOCK is converted to a 0-byte read and the last error is cleared. */
static void test_recv_wouldblock_returns_zero(void)
{
    g_recv_script.block_count = 1;
    g_recv_script.return_value = 0;

    char buf[64];
    int  r = hook_recv((SOCKET)1, buf, sizeof(buf), 0);

    CHECK(r == 0, "expected 0, got %d", r);
    CHECK(WSAGetLastError() == 0, "expected last error cleared, got %d", WSAGetLastError());
    CHECK(g_recv_script.call_count == 1, "expected 1 real_recv call, got %d",
          g_recv_script.call_count);
}

/* recv: normal data flows through unchanged. */
static void test_recv_passes_data_through(void)
{
    g_recv_script.payload = "hello";

    char buf[64] = {0};
    int  r = hook_recv((SOCKET)1, buf, sizeof(buf), 0);

    CHECK(r == 5, "expected 5 bytes, got %d", r);
    CHECK(memcmp(buf, "hello", 5) == 0, "buffer contents wrong");
}

/* recv: graceful close (real_recv == 0) must pass through unchanged on every
 * call. The close *report* is rate-limited (a polled dead socket would flood
 * and roll over the log), but the data path itself never changes shape.
 * Note: the diagnostic getsockopt probes may clobber the thread's winsock
 * last error (pre-existing); callers of recv() only consult it on -1. */
static void test_recv_graceful_close_passthrough_repeated(void)
{
    open_null_log_once();
    g_recv_script.return_value = 0;

    char buf[64];
    for (int i = 0; i < 3; i++)
    {
        int r = hook_recv((SOCKET)1, buf, sizeof(buf), 0);
        CHECK(r == 0, "call %d: expected 0 passthrough, got %d", i, r);
    }
    CHECK(g_recv_script.call_count == 3, "expected 3 real_recv calls, got %d",
          g_recv_script.call_count);
}

/* recv: non-wouldblock errors propagate unchanged. */
static void test_recv_propagates_other_errors(void)
{
    g_recv_script.final_error = WSAECONNRESET;

    char buf[64];
    int  r = hook_recv((SOCKET)1, buf, sizeof(buf), 0);

    CHECK(r == SOCKET_ERROR, "expected SOCKET_ERROR, got %d", r);
    CHECK(WSAGetLastError() == WSAECONNRESET, "expected WSAECONNRESET preserved, got %d",
          WSAGetLastError());
}

/* send: send buffer full N times, then drains. All bytes sent, retries logged. */
static void test_send_retries_then_succeeds(void)
{
    const char *msg = "abcdefghij"; /* 10 bytes */
    g_send_script.block_count = 3;  /* 3 wouldblocks, then full success */
    g_send_script.chunk_size = 0;   /* accept all on success */

    int r = hook_send((SOCKET)1, msg, 10, 0);

    CHECK(r == 10, "expected all 10 bytes, got %d", r);
    CHECK(g_sleep_calls == 3, "expected 3 sleeps, got %d", g_sleep_calls);
    CHECK(g_pump_calls == 3, "expected 3 message-pump calls during retries, got %d", g_pump_calls);
    CHECK(g_send_script.total_accepted == 10, "expected 10 bytes accepted, got %d",
          g_send_script.total_accepted);
    check_captured_bytes(msg, 10);
}

/* send: short writes loop until full payload is delivered. */
static void test_send_handles_partial_sends(void)
{
    const char *msg = "abcdefghij"; /* 10 bytes */
    g_send_script.chunk_size = 3;   /* 3+3+3+1 */

    int r = hook_send((SOCKET)1, msg, 10, 0);

    CHECK(r == 10, "expected 10 bytes, got %d", r);
    CHECK(g_send_script.call_count == 4, "expected 4 send calls, got %d", g_send_script.call_count);
    CHECK(g_sleep_calls == 0, "expected no sleeps on partial sends, got %d", g_sleep_calls);
    check_captured_bytes(msg, 10);
}

/* send: len <= 0 exits the retry loop immediately without ever calling into
 * winsock (documented passthrough of the original implementation). */
static void test_send_zero_length_noop_returns_zero(void)
{
    CHECK(hook_send((SOCKET)1, NULL, 0, 0) == 0, "zero-length send must return 0");
    CHECK(g_send_script.call_count == 0, "winsock must not be called for len=0, was %d times",
          g_send_script.call_count);
    CHECK(hook_send((SOCKET)1, NULL, -5, 0) == 0, "negative-length send must return 0");
    CHECK(g_send_script.call_count == 0,
          "winsock must not be called for negative len, was %d times", g_send_script.call_count);
    CHECK(g_sleep_calls == 0 && g_pump_calls == 0, "no retries expected");
}

/* send: WSAECONNRESET after partial progress returns the partial total, not SOCKET_ERROR. */
static void test_send_connreset_returns_partial(void)
{
    const char *msg = "abcdefghij";
    g_send_script.chunk_size = 4;
    g_send_script.abort_after = 4;
    g_send_script.abort_error = WSAECONNRESET;

    int r = hook_send((SOCKET)1, msg, 10, 0);

    CHECK(r == 4, "expected partial 4, got %d", r);
    CHECK(WSAGetLastError() == WSAECONNRESET, "expected WSAECONNRESET preserved, got %d",
          WSAGetLastError());
    check_captured_bytes(msg, 4);
}

/* send: WSAECONNABORTED with zero progress returns SOCKET_ERROR. */
static void test_send_connaborted_zero_progress(void)
{
    const char *msg = "abcdefghij";
    g_send_script.abort_after = 0;
    g_send_script.abort_error = WSAECONNABORTED;

    int r = hook_send((SOCKET)1, msg, 10, 0);

    CHECK(r == SOCKET_ERROR, "expected SOCKET_ERROR on zero-progress abort, got %d", r);
    CHECK(WSAGetLastError() == WSAECONNABORTED, "expected WSAECONNABORTED preserved, got %d",
          WSAGetLastError());
}

/* send: peer-closed (return 0) bails out and returns whatever was already sent. */
static void test_send_zero_indicates_closed(void)
{
    const char *msg = "abcdefghij";
    g_send_script.chunk_size = 3;
    g_send_script.zero_at = 6;

    int r = hook_send((SOCKET)1, msg, 10, 0);

    CHECK(r == 6, "expected 6 bytes before close, got %d", r);
    check_captured_bytes(msg, 6);
}

/* send: retry counter resets after a successful chunk, so an interleaved
 * pattern (block, send, block, send, ...) never accumulates toward max retries. */
static void test_send_retry_counter_resets(void)
{
    const char *msg = "abcd";
    g_send_script.chunk_size = 1;
    g_send_script.block_count = 2; /* 2 blocks ahead of every successful chunk */

    int r = hook_send((SOCKET)1, msg, 4, 0);

    CHECK(r == 4, "expected 4 bytes, got %d", r);
    CHECK(g_sleep_calls == 8, "expected 8 sleeps (2 per chunk x 4), got %d", g_sleep_calls);
    check_captured_bytes(msg, 4);
}

/* send: persistent WSAEWOULDBLOCK with zero progress exhausts SEND_MAX_RETRIES
 * and fails with WSAETIMEDOUT instead of hanging the game thread forever. */
static void test_send_max_retries_zero_progress_returns_timeout(void)
{
    const char *msg = "abcdefghij";
    g_send_script.chunk_size = 10;
    g_send_script.stall_after = 0;

    int r = hook_send((SOCKET)1, msg, 10, 0);

    CHECK(r == SOCKET_ERROR, "expected SOCKET_ERROR after retry cap, got %d", r);
    CHECK(WSAGetLastError() == WSAETIMEDOUT, "expected WSAETIMEDOUT, got %d", WSAGetLastError());
    CHECK(g_sleep_calls == SEND_MAX_RETRIES, "expected %d sleeps, got %d", SEND_MAX_RETRIES,
          g_sleep_calls);
    CHECK(g_pump_calls == SEND_MAX_RETRIES,
          "every retry wait must pump messages so the UI thread stays responsive; got %d",
          g_pump_calls);
    CHECK(g_send_script.call_count == SEND_MAX_RETRIES, "expected %d send calls, got %d",
          SEND_MAX_RETRIES, g_send_script.call_count);
}

/* send: bytes accepted before the stall are still reported; the retry cap
 * converts the failure to WSAETIMEDOUT but preserves the partial count. */
static void test_send_max_retries_keeps_partial_progress(void)
{
    const char *msg = "abcdefghij";
    g_send_script.chunk_size = 4;
    g_send_script.stall_after = 4;

    int r = hook_send((SOCKET)1, msg, 10, 0);

    CHECK(r == 4, "expected partial 4, got %d", r);
    CHECK(WSAGetLastError() == WSAETIMEDOUT, "expected WSAETIMEDOUT, got %d", WSAGetLastError());
    CHECK(g_sleep_calls == SEND_MAX_RETRIES, "expected %d sleeps after stall, got %d",
          SEND_MAX_RETRIES, g_sleep_calls);
    check_captured_bytes(msg, 4);
}

/* TCP_NODELAY is part of the fix, not of the harness: with the A/B baseline
 * active (NETWORKFIX_DISABLE=1 -> g_fix_active FALSE) the socket must keep the
 * game's original Nagle behaviour, or every baseline measurement is really
 * measuring a half-patched build. Uses a real socket: the option is observed
 * through getsockopt, not through a mock. */
static int nodelay_of(SOCKET s)
{
    int cur = 0;
    int len = sizeof(cur);
    if (getsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char *)&cur, &len) != 0)
        return -1;
    return cur ? 1 : 0;
}

static void test_nodelay_skipped_when_fix_inactive(void)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(s != INVALID_SOCKET, "socket() failed: %d", WSAGetLastError());
    CHECK(nodelay_of(s) == 0, "fresh socket should start with Nagle on, got %d", nodelay_of(s));

    g_fix_active = FALSE;
    maybe_set_nodelay(s);
    CHECK(nodelay_of(s) == 0, "baseline (g_fix_active=FALSE) must leave Nagle on, got %d",
          nodelay_of(s));

    g_fix_active = TRUE;
    maybe_set_nodelay(s);
    CHECK(nodelay_of(s) == 1, "fix active must set TCP_NODELAY, got %d", nodelay_of(s));

    closesocket(s);
}

/* send: non-server caller bypasses retry, raw WSAEWOULDBLOCK propagates */
static void test_send_non_server_passthrough(void)
{
    g_test_force_caller_server = FALSE;
    g_send_script.block_count = 3;
    g_send_script.chunk_size = 10;
    const char *msg = "abcdefghij";
    int         r = hook_send((SOCKET)1, msg, 10, 0);
    CHECK(r == SOCKET_ERROR, "expected SOCKET_ERROR on non-server passthrough, got %d", r);
    CHECK(WSAGetLastError() == WSAEWOULDBLOCK, "expected WSAEWOULDBLOCK preserved, got %d",
          WSAGetLastError());
    CHECK(g_sleep_calls == 0, "expected 0 sleeps on passthrough, got %d", g_sleep_calls);
    CHECK(g_pump_calls == 0, "expected 0 message-pump calls on passthrough, got %d", g_pump_calls);
    CHECK(g_send_script.call_count == 1, "passthrough must call winsock exactly once, got %d",
          g_send_script.call_count);
    g_test_force_caller_server = TRUE;
}

static void test_recv_non_server_passthrough(void)
{
    g_test_force_caller_server = FALSE;
    g_recv_script.block_count = 1;
    char buf[64];
    int  r = hook_recv((SOCKET)1, buf, sizeof(buf), 0);
    CHECK(r == SOCKET_ERROR, "expected SOCKET_ERROR passthrough, got %d", r);
    CHECK(WSAGetLastError() == WSAEWOULDBLOCK, "expected WSAEWOULDBLOCK preserved, got %d",
          WSAGetLastError());
    CHECK(g_recv_script.call_count == 1,
          "passthrough must not retry; expected exactly 1 real_recv call, got %d",
          g_recv_script.call_count);
    g_test_force_caller_server = TRUE;
}

/* ---- srv_gameStreamReader mock + tests ---- */
static int g_srv_call_count;
static int g_srv_return;
static int g_srv_set_ctx_e; /* if non-zero, mock writes this into ctx[SRV_CTX_ERROR_INDEX] */

static int __cdecl mock_srv(int *ctx, int received, int totalLen)
{
    (void)received;
    (void)totalLen;
    g_srv_call_count++;
    if (g_srv_set_ctx_e != 0)
    {
        ctx[SRV_CTX_ERROR_INDEX] = g_srv_set_ctx_e;
    }
    return g_srv_return;
}

static void reset_srv_state(void)
{
    g_srv_call_count = 0;
    g_srv_return = 0;
    g_srv_set_ctx_e = 0;
    real_srv_gameStreamReader = mock_srv;
}

static void test_srv_null_ctx_returns_minus_one(void)
{
    reset_srv_state();
    int r = hook_srv_gameStreamReader(NULL, 100, 200);
    CHECK(r == -1, "expected -1 on NULL ctx, got %d", r);
    CHECK(g_srv_call_count == 0, "expected mock not called, was called %d times", g_srv_call_count);
}

static void test_srv_negative_ctx_e_is_zeroed(void)
{
    reset_srv_state();
    g_srv_return = 42;
    g_srv_set_ctx_e = -7;

    int ctx[32] = {0};
    int r = hook_srv_gameStreamReader(ctx, 100, 200);

    CHECK(r == 42, "expected return 42, got %d", r);
    CHECK(ctx[SRV_CTX_ERROR_INDEX] == 0, "expected ctx[SRV_CTX_ERROR_INDEX] zeroed, got %d",
          ctx[SRV_CTX_ERROR_INDEX]);
}

static void test_srv_negative_return_is_zeroed(void)
{
    reset_srv_state();
    g_srv_return = -5;

    int ctx[32] = {0};
    int r = hook_srv_gameStreamReader(ctx, 100, 200);

    CHECK(r == 0, "expected return 0 (was -5), got %d", r);
}

static void test_srv_clean_passes_through(void)
{
    reset_srv_state();
    g_srv_return = 123;

    int ctx[32] = {0};
    ctx[SRV_CTX_ERROR_INDEX] = 50;
    int r = hook_srv_gameStreamReader(ctx, 100, 200);

    CHECK(r == 123, "expected return 123, got %d", r);
    CHECK(ctx[SRV_CTX_ERROR_INDEX] == 50, "expected ctx[SRV_CTX_ERROR_INDEX] untouched, got %d",
          ctx[SRV_CTX_ERROR_INDEX]);
}

/* ---- pattern matcher tests ---- */
static void test_pattern_finds_exact_match(void)
{
    const unsigned char hay[] = {0xDE, 0xAD, 0x51, 0x8B, 0x4C, 0x24, 0xBE, 0xEF};
    const unsigned char needle[] = {0x51, 0x8B, 0x4C, 0x24};
    const unsigned char mask[] = {0xFF, 0xFF, 0xFF, 0xFF};

    long off = find_pattern_in_memory(hay, sizeof(hay), needle, mask, sizeof(needle));
    CHECK(off == 2, "expected offset 2, got %ld", off);
}

static void test_pattern_returns_minus_one_when_absent(void)
{
    const unsigned char hay[] = {0xDE, 0xAD, 0xBE, 0xEF};
    const unsigned char needle[] = {0x51, 0x8B};
    const unsigned char mask[] = {0xFF, 0xFF};

    long off = find_pattern_in_memory(hay, sizeof(hay), needle, mask, sizeof(needle));
    CHECK(off == -1, "expected -1, got %ld", off);
}

static void test_pattern_mask_ignores_wildcards(void)
{
    /* Haystack differs in the wildcard byte (offset 1 of match), exact bytes match. */
    const unsigned char hay[] = {0x00, 0x51, 0xAB, 0x4C, 0x24, 0x00};
    const unsigned char needle[] = {0x51, 0x00, 0x4C, 0x24}; /* needle[1] is wildcard */
    const unsigned char mask[] = {0xFF, 0x00, 0xFF, 0xFF};

    long off = find_pattern_in_memory(hay, sizeof(hay), needle, mask, sizeof(needle));
    CHECK(off == 1, "expected offset 1 with wildcard, got %ld", off);
}

/* Matches at the region edges: offset 0, flush with the end, and a haystack
 * exactly the size of the needle. Pins the i <= size - needle_size loop bound. */
static void test_pattern_matches_at_region_edges(void)
{
    const unsigned char needle[] = {0x51, 0x8B};
    const unsigned char mask[] = {0xFF, 0xFF};

    const unsigned char head[] = {0x51, 0x8B, 0xDE, 0xAD};
    CHECK(find_pattern_in_memory(head, sizeof(head), needle, mask, sizeof(needle)) == 0,
          "expected match at offset 0");

    const unsigned char tail[] = {0xDE, 0xAD, 0x51, 0x8B};
    CHECK(find_pattern_in_memory(tail, sizeof(tail), needle, mask, sizeof(needle)) == 2,
          "expected match flush with region end");

    CHECK(find_pattern_in_memory(needle, sizeof(needle), needle, mask, sizeof(needle)) == 0,
          "expected match when haystack equals needle");
}

static void test_pattern_rejects_when_haystack_too_small(void)
{
    const unsigned char hay[] = {0x51};
    const unsigned char needle[] = {0x51, 0x8B};
    const unsigned char mask[] = {0xFF, 0xFF};

    long off = find_pattern_in_memory(hay, sizeof(hay), needle, mask, sizeof(needle));
    CHECK(off == -1, "expected -1 on undersized haystack, got %ld", off);
}

static void test_pattern_rejects_null_args(void)
{
    const unsigned char needle[] = {0x51};
    const unsigned char mask[] = {0xFF};

    CHECK(find_pattern_in_memory(NULL, 10, needle, mask, 1) == -1, "expected -1 on NULL haystack");
    CHECK(find_pattern_in_memory(needle, 10, NULL, mask, 1) == -1, "expected -1 on NULL needle");
    CHECK(find_pattern_in_memory(needle, 10, needle, NULL, 1) == -1, "expected -1 on NULL mask");
    CHECK(find_pattern_in_memory(needle, 10, needle, mask, 0) == -1,
          "expected -1 on zero needle_size");
}

/* ---- validate_function_prologue tests ---- */

/* Build a synthetic function prologue blob.
 * offsets 0..17 prologue bytes, [18..23] JZ, [24..27] body, [28..33] JNZ,
 * remaining bytes filler. JZ/JNZ relative offsets are 32-bit signed. */
static void build_valid_prologue(unsigned char *blob, size_t blob_size, int32_t jz_rel,
                                 int32_t jnz_rel)
{
    memset(blob, 0x90, blob_size); /* NOP filler */
    blob[0] = 0x51;                /* PUSH ECX */
    /* JZ at offset 17 (0F 84 rel32) operand at 19-22, next instr at 23 */
    blob[17] = 0x0F;
    blob[18] = 0x84;
    memcpy(blob + 19, &jz_rel, sizeof(jz_rel));
    /* JNZ at offset 27 (0F 85 rel32) operand at 29-32, next instr at 33 */
    blob[27] = 0x0F;
    blob[28] = 0x85;
    memcpy(blob + 29, &jnz_rel, sizeof(jnz_rel));
}

static void test_validate_accepts_in_bounds_prologue(void)
{
    unsigned char blob[128];
    build_valid_prologue(blob, sizeof(blob), 10, 5); /* targets land inside blob */
    BOOL ok = validate_function_prologue(blob, 0, sizeof(blob));
    CHECK(ok == TRUE, "expected TRUE, got %d", ok);
}

static void test_validate_rejects_missing_push_ecx(void)
{
    unsigned char blob[128];
    build_valid_prologue(blob, sizeof(blob), 10, 5);
    blob[0] = 0x90; /* not PUSH ECX */
    BOOL ok = validate_function_prologue(blob, 0, sizeof(blob));
    CHECK(ok == FALSE, "expected FALSE on missing PUSH ECX, got %d", ok);
}

static void test_validate_rejects_jz_out_of_bounds(void)
{
    unsigned char blob[128];
    /* huge positive offset -> jz_target = 24 + huge >= module_size */
    build_valid_prologue(blob, sizeof(blob), 0x7FFFFFFF, 5);
    BOOL ok = validate_function_prologue(blob, 0, sizeof(blob));
    CHECK(ok == FALSE, "expected FALSE on out-of-bounds JZ, got %d", ok);
}

static void test_validate_rejects_jnz_out_of_bounds(void)
{
    unsigned char blob[128];
    build_valid_prologue(blob, sizeof(blob), 5, 0x7FFFFFFF);
    BOOL ok = validate_function_prologue(blob, 0, sizeof(blob));
    CHECK(ok == FALSE, "expected FALSE on out-of-bounds JNZ, got %d", ok);
}

static void test_validate_rejects_when_too_close_to_end(void)
{
    unsigned char blob[128];
    build_valid_prologue(blob, sizeof(blob), 5, 5);
    /* rva_offset such that rva_offset + 50 >= module_size */
    BOOL ok = validate_function_prologue(blob, 90, sizeof(blob));
    CHECK(ok == FALSE, "expected FALSE when fewer than 50 bytes remain, got %d", ok);
}

/* A near-4G rva_offset must be rejected by the size gate itself: the addition
 * is widened to 64-bit, so the sum cannot wrap into a small in-range value
 * and send the prologue reads outside the fixture (regression for 32-bit
 * DWORD arithmetic). */
static void test_validate_rejects_rva_offset_near_uint32_max(void)
{
    unsigned char blob[128];
    build_valid_prologue(blob, sizeof(blob), 5, 5);
    BOOL ok = validate_function_prologue(blob, 0xFFFFFFFEu, sizeof(blob));
    CHECK(ok == FALSE, "expected FALSE on near-4G rva_offset, got %d", ok);
}

/* Signed rel32 targets can point backwards; a target below the module base
 * must be rejected just like one past the end. */
static void test_validate_rejects_negative_jump_targets(void)
{
    unsigned char blob[128];

    build_valid_prologue(blob, sizeof(blob), -40, 5); /* jz_target = 0 + 23 - 40 < 0 */
    CHECK(validate_function_prologue(blob, 0, sizeof(blob)) == FALSE,
          "expected FALSE on negative JZ target");

    build_valid_prologue(blob, sizeof(blob), 5, -40); /* jnz_target = 0 + 33 - 40 < 0 */
    CHECK(validate_function_prologue(blob, 0, sizeof(blob)) == FALSE,
          "expected FALSE on negative JNZ target");
}

/* ---- find_first_valid_match tests (scan-all-candidates contract) ---- */

#define SCAN_BUF_SIZE 160u

/* The srv_gameStreamReader signature bytes with wildcards zeroed, pinned to
 * src/pattern_matcher.c's SRV_GAMESTREAMREADER_PATTERN; shared by the
 * synthetic-image stamper below and the real-fixture uniqueness scan. */
static const unsigned char SRV_PATTERN_BYTES[] = {
    0x51, 0x8B, 0x4C, 0x24, 0x0C, 0x53, 0x55, 0x8B, 0x6C, 0x24, 0x10, 0x56,
    0x57, 0x85, 0xED, 0x8B, 0xF1, 0x0F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x80,
    0x7D, 0x5C, 0x72, 0x0F, 0x85, 0x00, 0x00, 0x00, 0x00, 0x8B, 0x45, 0x38,
};

/* Stamps a full 36-byte pattern instance (wildcard positions zeroed) at `off`
 * and patches both rel32 branch operands so their absolute targets are
 * jz_target_abs / jnz_target_abs. */
static void stamp_pattern_instance(unsigned char *buf, size_t buf_size, size_t off,
                                   int32_t jz_target_abs, int32_t jnz_target_abs)
{
    CHECK(off + sizeof(SRV_PATTERN_BYTES) <= buf_size, "instance does not fit test buffer");
    memcpy(buf + off, SRV_PATTERN_BYTES, sizeof(SRV_PATTERN_BYTES));
    /* JZ operand at instance offset 19 (opcode ends at 23), JNZ at 29 (ends at 33). */
    int32_t jz_rel = jz_target_abs - (int32_t)(off + 23);
    int32_t jnz_rel = jnz_target_abs - (int32_t)(off + 33);
    memcpy(buf + off + 19, &jz_rel, sizeof(jz_rel));
    memcpy(buf + off + 29, &jnz_rel, sizeof(jnz_rel));
}

/* An earlier candidate that fails validation must not mask a later valid one:
 * the scan continues and accepts the first candidate that validates. */
static void test_scan_accepts_first_valid_skips_earlier_invalid(void)
{
    unsigned char buf[SCAN_BUF_SIZE];
    memset(buf, 0xCC, sizeof(buf));
    stamp_pattern_instance(buf, sizeof(buf), 8, 0x40000000, 5); /* JZ target out of bounds */
    stamp_pattern_instance(buf, sizeof(buf), 96, 100, 120);     /* targets inside buffer */

    DWORD                rva = 0;
    PATTERN_MATCH_RESULT r = find_first_valid_match(buf, sizeof(buf), &rva);
    CHECK(r == PATTERN_MATCH_SUCCESS, "expected SUCCESS, got %d (%s)", (int)r,
          pattern_match_result_to_string(r));
    CHECK(rva == 96, "expected the second (valid) candidate at RVA 96, got 0x%X", (unsigned)rva);
}

/* Occurrences exist but none validates: VALIDATION_FAILED, no RVA reported.
 * The composite zeroes found_rva before calling, so failure must report 0. */
static void test_scan_reports_validation_failed_when_all_rejected(void)
{
    unsigned char buf[SCAN_BUF_SIZE];
    memset(buf, 0xCC, sizeof(buf));
    stamp_pattern_instance(buf, sizeof(buf), 8, 0x40000000, 5);

    DWORD                rva = 0;
    PATTERN_MATCH_RESULT r = find_first_valid_match(buf, sizeof(buf), &rva);
    CHECK(r == PATTERN_MATCH_VALIDATION_FAILED, "expected VALIDATION_FAILED, got %d", (int)r);
    CHECK(rva == 0, "no RVA may be reported when every candidate is rejected, got 0x%X",
          (unsigned)rva);
}

/* No occurrence at all: NOT_FOUND. */
static void test_scan_reports_not_found_without_occurrences(void)
{
    unsigned char buf[SCAN_BUF_SIZE];
    memset(buf, 0xCC, sizeof(buf));

    DWORD                rva = 0xDEADBEEF;
    PATTERN_MATCH_RESULT r = find_first_valid_match(buf, sizeof(buf), &rva);
    CHECK(r == PATTERN_MATCH_NOT_FOUND, "expected NOT_FOUND, got %d (%s)", (int)r,
          pattern_match_result_to_string(r));
}

/* ---- SHA256 tests ---- */

static BOOL make_temp_path(wchar_t *out, size_t out_chars)
{
    wchar_t tmpDir[MAX_PATH];
    DWORD   len = GetTempPathW(MAX_PATH, tmpDir);
    if (len == 0 || len >= MAX_PATH)
        return FALSE;
    wchar_t tmpFile[MAX_PATH];
    if (GetTempFileNameW(tmpDir, L"nfx", 0, tmpFile) == 0)
        return FALSE;
    // GetTempFileName creates the file; the caller controls it, so delete it and return the path
    DeleteFileW(tmpFile);
    if (wcslen(tmpFile) >= out_chars)
        return FALSE;
    wcscpy(out, tmpFile);
    return TRUE;
}

static BOOL write_temp_file(const wchar_t *path, const void *data, DWORD size)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    DWORD written = 0;
    BOOL  ok = TRUE;
    if (size > 0)
        ok = WriteFile(h, data, size, &written, NULL) && written == size;
    CloseHandle(h);
    return ok;
}

static BOOL write_temp_file_tmp(const void *data, DWORD size, wchar_t *out_path, size_t out_size)
{
    if (!make_temp_path(out_path, out_size))
        return FALSE;
    return write_temp_file(out_path, data, size);
}

static BOOL is_lowercase_hex_64(const char *s)
{
    for (int i = 0; i < 64; i++)
    {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return FALSE;
    }
    return s[64] == '\0';
}

/* Round-trip: same input -> same hash, different input -> different hash. */
static void test_sha256_deterministic_and_collision_free_for_distinct_inputs(void)
{
    wchar_t p1[MAX_PATH], p2[MAX_PATH];
    CHECK(write_temp_file_tmp("hello world", 11, p1, MAX_PATH) == TRUE,
          "could not write temp file p1");
    CHECK(write_temp_file_tmp("hello world!", 12, p2, MAX_PATH) == TRUE,
          "could not write temp file p2");

    char h1[SHA256_HEX_SIZE] = {0}, h1_again[SHA256_HEX_SIZE] = {0}, h2[SHA256_HEX_SIZE] = {0};
    CHECK(calculate_file_sha256(p1, h1, sizeof(h1)) == TRUE, "hash p1 failed");
    CHECK(calculate_file_sha256(p1, h1_again, sizeof(h1_again)) == TRUE, "hash p1 again failed");
    CHECK(calculate_file_sha256(p2, h2, sizeof(h2)) == TRUE, "hash p2 failed");

    CHECK(is_lowercase_hex_64(h1), "h1 not 64 lowercase hex chars: %s", h1);
    CHECK(strcmp(h1, h1_again) == 0, "deterministic check failed: %s vs %s", h1, h1_again);
    CHECK(strcmp(h1, h2) != 0, "different inputs produced same hash: %s", h1);

    DeleteFileW(p1);
    DeleteFileW(p2);
}

static void test_sha256_empty_file(void)
{
    wchar_t path[MAX_PATH];
    CHECK(write_temp_file_tmp("", 0, path, MAX_PATH) == TRUE, "could not write temp file");

    char hash[SHA256_HEX_SIZE] = {0};
    BOOL ok = calculate_file_sha256(path, hash, sizeof(hash));
    CHECK(ok == TRUE, "calculate_file_sha256 failed");
    CHECK(is_lowercase_hex_64(hash), "hash not 64 lowercase hex chars: %s", hash);
    // Known SHA256 of empty file per FIPS-180
    CHECK(strcmp(hash, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0,
          "empty file hash mismatch: %s", hash);

    DeleteFileW(path);
}

/* FIPS 180-4 known-answer vectors on non-empty input. "abc" covers the short
 * single-block case; the 56-byte message forces padding into a second block,
 * the multi-block path exercised when hashing server.dll-sized files. */
static void test_sha256_fips_known_answers(void)
{
    static const struct
    {
        const char *data;
        const char *hash;
    } vectors[] = {
        {"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
    };

    for (unsigned long i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++)
    {
        wchar_t path[MAX_PATH];
        CHECK(write_temp_file_tmp(vectors[i].data, (DWORD)strlen(vectors[i].data), path,
                                  MAX_PATH) == TRUE,
              "vector %lu: could not write temp file", i);

        char hash[SHA256_HEX_SIZE] = {0};
        CHECK(calculate_file_sha256(path, hash, sizeof(hash)) == TRUE, "vector %lu: hash failed",
              i);
        CHECK(strcmp(hash, vectors[i].hash) == 0, "vector %lu mismatch: got %s", i, hash);

        DeleteFileW(path);
    }
}

static void test_sha256_missing_file_returns_false(void)
{
    char hash[SHA256_HEX_SIZE] = {0};
    BOOL ok = calculate_file_sha256(L"does_not_exist_xyz.bin", hash, sizeof(hash));
    CHECK(ok == FALSE, "expected FALSE on missing file, got TRUE");
}

static void test_sha256_undersized_buffer_returns_false(void)
{
    wchar_t path[MAX_PATH];
    CHECK(write_temp_file_tmp("abc", 3, path, MAX_PATH) == TRUE, "could not write temp file");

    char hash[10] = {0}; /* too small for 64-char hex + NUL */
    BOOL ok = calculate_file_sha256(path, hash, sizeof(hash));
    CHECK(ok == FALSE, "expected FALSE on undersized buffer, got TRUE");

    DeleteFileW(path);
}

/* ---- known_versions table sanity ---- */

/* Entries are strcmp-matched against the lowercase-hex output of
 * calculate_file_sha256 and their target_rva is added to the loaded module
 * base, so a malformed row (wrong hex case/length, zero RVA) would silently
 * break version detection for that build unless its exact fixture DLL
 * happens to be present. */
static void test_known_versions_table_entries_are_wellformed(void)
{
    int count = 0;
    for (; known_versions[count].sha256_hash != NULL; count++)
    {
        const server_version_info_t *v = &known_versions[count];
        CHECK(is_lowercase_hex_64(v->sha256_hash), "entry %d: hash not 64 lowercase hex chars: %s",
              count, v->sha256_hash);
        CHECK(v->target_rva != 0, "entry %d (%s): target_rva must be nonzero", count,
              v->version_name ? v->version_name : "(null)");
        CHECK(v->version_name != NULL && v->version_name[0] != '\0',
              "entry %d: version_name missing or empty", count);
    }
    CHECK(count >= 1, "known_versions table must not be empty");

    /* Production lookup loops stop at a NULL hash; the sentinel must also
     * zero every other field so iteration can never read stale data. */
    CHECK(known_versions[count].target_rva == 0 && known_versions[count].version_name == NULL,
          "table must end with a full zero sentinel entry");

    for (int i = 0; i < count; i++)
    {
        for (int j = i + 1; j < count; j++)
        {
            CHECK(strcmp(known_versions[i].sha256_hash, known_versions[j].sha256_hash) != 0,
                  "duplicate hash maps %s and %s to one version", known_versions[i].version_name,
                  known_versions[j].version_name);
        }
    }
}

/* ---- get_server_path_from_ini tests ---- */

/* Writes a game.ini next to the running .exe (where the function looks). Returns
 * the absolute ini path so the test can delete it after. */
static BOOL write_ini_next_to_exe(const char *contents, char *out_path, size_t out_path_size)
{
    char exe_path[MAX_PATH];
    if (GetModuleFileNameA(NULL, exe_path, sizeof(exe_path)) == 0)
        return FALSE;

    char *last_sep = strrchr(exe_path, '\\');
    if (!last_sep)
        last_sep = strrchr(exe_path, '/');
    if (!last_sep)
        return FALSE;
    *(last_sep + 1) = '\0';

    int n = snprintf(out_path, out_path_size, "%sgame.ini", exe_path);
    if (n < 0 || (size_t)n >= out_path_size)
        return FALSE;

    HANDLE h =
        CreateFileA(out_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    DWORD written = 0;
    DWORD len = (DWORD)strlen(contents);
    BOOL  ok = WriteFile(h, contents, len, &written, NULL) && written == len;
    CloseHandle(h);
    return ok;
}

/* Writes `contents` as game.ini next to the running .exe, reads the server
 * path back through get_server_path_from_ini(), and compares against
 * `expected` (NULL expects a NULL return). Deletes the ini afterwards. */
static void check_ini_value(const char *contents, const char *expected)
{
    char ini_path[MAX_PATH];
    CHECK(write_ini_next_to_exe(contents, ini_path, sizeof(ini_path)) == TRUE,
          "could not write game.ini");

    const char *p = get_server_path_from_ini(GetModuleHandleA(NULL));
    if (expected)
    {
        CHECK(p != NULL, "expected non-NULL");
        if (p)
        {
            CHECK(strcmp(p, expected) == 0, "got: %s", p);
        }
    }
    else
    {
        CHECK(p == NULL, "expected NULL, got: %s", p ? p : "(null)");
    }

    DeleteFileA(ini_path);
}

static void test_ini_returns_unquoted_path(void)
{
    check_ini_value("[Network]\r\nServer=foo\\bar\\server.dll\r\n", "foo\\bar\\server.dll");
}

static void test_ini_strips_surrounding_quotes(void)
{
    check_ini_value("[Network]\r\nServer=\"C:\\path with space\\server.dll\"\r\n",
                    "C:\\path with space\\server.dll");
}

static void test_ini_missing_key_returns_null(void)
{
    check_ini_value("[Other]\r\nKey=value\r\n", NULL);
}

static void test_ini_missing_file_returns_null(void)
{
    /* Make sure no game.ini exists next to the exe */
    char exe_path[MAX_PATH];
    GetModuleFileNameA(NULL, exe_path, sizeof(exe_path));
    char *sep = strrchr(exe_path, '\\');
    if (!sep)
        sep = strrchr(exe_path, '/');
    if (sep)
    {
        *(sep + 1) = '\0';
        char ini_path[MAX_PATH];
        snprintf(ini_path, sizeof(ini_path), "%sgame.ini", exe_path);
        DeleteFileA(ini_path);
    }

    const char *p = get_server_path_from_ini(GetModuleHandleA(NULL));
    CHECK(p == NULL, "expected NULL, got: %s", p ? p : "(null)");
}

static void test_ini_null_module_returns_null(void)
{
    const char *p = get_server_path_from_ini(NULL);
    CHECK(p == NULL, "expected NULL on NULL hModule, got: %s", p ? p : "(null)");
}

static void test_ini_prefers_serverpath_key(void)
{
    check_ini_value("[Network]\r\nServer=legacy\\server.dll\r\nServerPath=Server\\server.dll\r\n",
                    "Server\\server.dll");
}

static void test_is_safe_server_path_rejects_absolute_and_traversal(void)
{
    CHECK(is_safe_server_path("Server\\server.dll") == TRUE, "relative .dll should be accepted");
    CHECK(is_safe_server_path("Server/SUB.DLL") == TRUE,
          "extension match is case-insensitive and forward slashes are relative");
    CHECK(is_safe_server_path("C:\\Guild\\server.dll") == FALSE,
          "drive-letter path should be rejected");
    CHECK(is_safe_server_path("\\\\unc\\share\\server.dll") == FALSE,
          "UNC path should be rejected");
    CHECK(is_safe_server_path("/abs/server.dll") == FALSE,
          "rooted forward-slash path should be rejected");
    CHECK(is_safe_server_path("Server\\..\\server.dll") == FALSE, "traversal should be rejected");
    CHECK(is_safe_server_path("a..b\\server.dll") == FALSE,
          "any embedded '..' must be rejected (conservative strstr check)");
    CHECK(is_safe_server_path("Server\\server.exe") == FALSE, "non-dll should be rejected");
    CHECK(is_safe_server_path("") == FALSE, "empty path should be rejected");
    CHECK(is_safe_server_path(NULL) == FALSE, "NULL path should be rejected");
}

static void test_path_is_within_dir_requires_separator(void)
{
    CHECK(path_is_within_dir("C:\\Guild\\Server\\server.dll", "C:\\Guild") == TRUE,
          "descendant should match");
    CHECK(path_is_within_dir("c:\\guild\\x.dll", "C:\\GUILD") == TRUE,
          "prefix comparison is case-insensitive");
    CHECK(path_is_within_dir("C:\\Guild", "C:\\Guild") == TRUE, "exact dir should match");
    CHECK(path_is_within_dir("C:\\GuildExtra\\server.dll", "C:\\Guild") == FALSE,
          "prefix sibling must not match");
    CHECK(path_is_within_dir("C:\\Other\\server.dll", "C:\\Guild") == FALSE,
          "unrelated dir should not match");
    CHECK(path_is_within_dir(NULL, "C:\\Guild") == FALSE, "NULL path should not match");
    CHECK(path_is_within_dir("C:\\Guild\\x.dll", NULL) == FALSE, "NULL dir should not match");
    CHECK(path_is_within_dir("C:\\Guild\\x.dll", "") == FALSE, "empty dir should not match");
}

/* An empty value (quoted or bare) counts as absent so callers fall back to
 * the documented default location instead of trying to load an empty path. */
static void test_ini_empty_quoted_value_returns_null(void)
{
    check_ini_value("[Network]\r\nServerPath=\"\"\r\n", NULL);
}

static void test_ini_empty_legacy_key_returns_null(void)
{
    check_ini_value("[Network]\r\nServer=\r\n", NULL);
}

/* Empty ServerPath must still let the legacy Server key win. */
static void test_ini_empty_serverpath_falls_back_to_server_key(void)
{
    check_ini_value("[Network]\r\nServerPath=\"\"\r\nServer=legacy\\server.dll\r\n",
                    "legacy\\server.dll");
}

/* ---- find_kernel32_sleep_thunk tests (synthetic mapped images) ---- */

/* Fixed 4-aligned layout of the synthetic image so casting to PE structs
 * stays aligned (the walker casts mapped bytes to struct pointers). */
#define FP_DOS_OFF 0u
#define FP_NT_OFF 64u    /* IMAGE_NT_HEADERS32: 248 bytes, ends at 312 */
#define FP_DESC_OFF 312u /* one IMAGE_IMPORT_DESCRIPTOR, ends at 332 */
#define FP_DLLNAME_OFF 336u
#define FP_NAMETHUNK_OFF 352u
#define FP_IAT_OFF 368u
#define FP_IBN_OFF 384u /* WORD Hint at 384, variable-length Name at 386 */
#define FP_IMAGE_SIZE 512u

static unsigned char g_fake_pe[FP_IMAGE_SIZE];

/* Builds a minimal mapped image the walker accepts: DOS+NT headers, one
 * import descriptor, a single hint/name thunk pair for `import_name`, and an
 * IAT slot holding a marker value. Zero fill provides every NUL terminator
 * and both sentinel thunks; unterminated variants re-poison the tail. */
static void build_fake_pe(const char *dll_name, const char *import_name)
{
    memset(g_fake_pe, 0, sizeof(g_fake_pe));

    ((IMAGE_DOS_HEADER *)(g_fake_pe + FP_DOS_OFF))->e_magic = IMAGE_DOS_SIGNATURE;
    ((IMAGE_DOS_HEADER *)(g_fake_pe + FP_DOS_OFF))->e_lfanew = FP_NT_OFF;

    ((IMAGE_NT_HEADERS *)(g_fake_pe + FP_NT_OFF))->Signature = IMAGE_NT_SIGNATURE;

    IMAGE_DATA_DIRECTORY *dir = &((IMAGE_NT_HEADERS *)(g_fake_pe + FP_NT_OFF))
                                     ->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    dir->VirtualAddress = FP_DESC_OFF;
    dir->Size = sizeof(IMAGE_IMPORT_DESCRIPTOR);

    IMAGE_IMPORT_DESCRIPTOR *desc = (IMAGE_IMPORT_DESCRIPTOR *)(g_fake_pe + FP_DESC_OFF);
    desc->OriginalFirstThunk = FP_NAMETHUNK_OFF;
    desc->FirstThunk = FP_IAT_OFF;
    desc->Name = FP_DLLNAME_OFF;

    memcpy(g_fake_pe + FP_DLLNAME_OFF, dll_name, strlen(dll_name));
    memcpy(g_fake_pe + FP_IBN_OFF + offsetof(IMAGE_IMPORT_BY_NAME, Name), import_name,
           strlen(import_name));
    ((IMAGE_THUNK_DATA *)(g_fake_pe + FP_NAMETHUNK_OFF))[0].u1.AddressOfData = FP_IBN_OFF;
    ((IMAGE_THUNK_DATA *)(g_fake_pe + FP_IAT_OFF))[0].u1.Function = 0x00451337;
}

static void setup_walker(void)
{
    g_hServerDll = (HMODULE)(uintptr_t)g_fake_pe;
    g_server_size = sizeof(g_fake_pe);
}

static void teardown_walker(void)
{
    g_hServerDll = NULL;
    g_server_size = 0;
}

/* Well-formed KERNEL32!Sleep import resolves to the IAT slot. */
static void test_sleep_thunk_found_in_well_formed_image(void)
{
    build_fake_pe("KERNEL32.dll", "Sleep");
    setup_walker();
    const IMAGE_THUNK_DATA *thunk = find_kernel32_sleep_thunk();
    CHECK(thunk == (IMAGE_THUNK_DATA *)(g_fake_pe + FP_IAT_OFF),
          "expected IAT slot at offset %u, got %p", FP_IAT_OFF, (void *)thunk);
    teardown_walker();
}

/* DLL name matching is case-insensitive, as with _stricmp before. */
static void test_sleep_thunk_matches_dll_name_case_insensitively(void)
{
    build_fake_pe("kernel32.dll", "Sleep");
    setup_walker();
    CHECK(find_kernel32_sleep_thunk() == (IMAGE_THUNK_DATA *)(g_fake_pe + FP_IAT_OFF),
          "expected match for lowercase dll name");
    teardown_walker();
}

/* A different DLL must not match. */
static void test_sleep_thunk_rejects_other_dll(void)
{
    build_fake_pe("OTHER32.dll", "Sleep");
    setup_walker();
    CHECK(find_kernel32_sleep_thunk() == NULL, "expected NULL for non-KERNEL32 dll");
    teardown_walker();
}

/* Corrupt-PE shape: the import name runs to the end of the image with no NUL.
 * The walk must reject it without ever reading past the declared module size
 * (strcmp would chase the missing terminator out of bounds). */
static void test_sleep_thunk_rejects_unterminated_import_name(void)
{
    build_fake_pe("KERNEL32.dll", "Sleep");
    memset(g_fake_pe + FP_IBN_OFF + offsetof(IMAGE_IMPORT_BY_NAME, Name) + strlen("Sleep"), 'X',
           sizeof(g_fake_pe) - FP_IBN_OFF - offsetof(IMAGE_IMPORT_BY_NAME, Name) - strlen("Sleep"));
    setup_walker();
    CHECK(find_kernel32_sleep_thunk() == NULL,
          "expected NULL when import name lacks its NUL terminator");
    teardown_walker();
}

/* Corrupt-PE shape: the KERNEL32.dll name itself is unterminated. */
static void test_sleep_thunk_rejects_unterminated_dll_name(void)
{
    build_fake_pe("KERNEL32.dll", "Sleep");
    memset(g_fake_pe + FP_DLLNAME_OFF + strlen("KERNEL32.dll"), 'X',
           sizeof(g_fake_pe) - FP_DLLNAME_OFF - strlen("KERNEL32.dll"));
    setup_walker();
    CHECK(find_kernel32_sleep_thunk() == NULL,
          "expected NULL when the dll name lacks its NUL terminator");
    teardown_walker();
}

/* Truncated view: the thunk's AddressOfData points at the first byte past the
 * declared module size; every dereference must stay inside that size. */
static void test_sleep_thunk_rejects_rva_past_module_end(void)
{
    build_fake_pe("KERNEL32.dll", "Sleep");
    setup_walker();
    g_server_size = FP_IBN_OFF; /* AddressOfData targets offset 384 = size -> out of view */
    CHECK(find_kernel32_sleep_thunk() == NULL, "expected NULL when RVA leaves the declared view");
    teardown_walker();
}

/* Truncated view ending flush with the first name thunk: the sentinel read for
 * the NEXT thunk would land exactly past the declared size. The walk must stop
 * on the bounds check without ever dereferencing beyond the view. */
static void test_sleep_thunk_sentinel_outside_view_returns_null(void)
{
    build_fake_pe("KERNEL32.dll", "Sleep");
    setup_walker();
    g_server_size = FP_NAMETHUNK_OFF + sizeof(IMAGE_THUNK_DATA);
    CHECK(find_kernel32_sleep_thunk() == NULL,
          "expected NULL when the thunk array ends flush with the module size");
    teardown_walker();
}

/* Bounds arithmetic must be wrap-safe: a crafted 32-bit header field near 2^32
 * must not overflow the "offset + struct size" sum back below the image size
 * and send the walk ~4 GB outside the mapped view. */
static void test_sleep_thunk_rejects_e_lfanew_wrap(void)
{
    build_fake_pe("KERNEL32.dll", "Sleep");
    /* 0xFFFFFF58 + sizeof(IMAGE_NT_HEADERS)=248 wraps to 80 <= image size on a
     * 32-bit size_t; as a signed LONG it is also negative (before the base). */
    ((IMAGE_DOS_HEADER *)(g_fake_pe + FP_DOS_OFF))->e_lfanew = (LONG)0xFFFFFF58;
    setup_walker();
    CHECK(find_kernel32_sleep_thunk() == NULL,
          "expected NULL when e_lfanew + NT header size wraps 32-bit");
    teardown_walker();
}

static void test_sleep_thunk_rejects_import_dir_wrap(void)
{
    build_fake_pe("KERNEL32.dll", "Sleep");
    /* 0xFFFFFF00 + 0x200 wraps to 0x100 <= image size on a 32-bit size_t;
     * the old check passed and dereferenced base+VirtualAddress out of view. */
    IMAGE_DATA_DIRECTORY *dir = &((IMAGE_NT_HEADERS *)(g_fake_pe + FP_NT_OFF))
                                     ->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    dir->VirtualAddress = 0xFFFFFF00u;
    dir->Size = 0x200;
    setup_walker();
    CHECK(find_kernel32_sleep_thunk() == NULL,
          "expected NULL when VirtualAddress + Size wraps 32-bit");
    teardown_walker();
}

/* ---- server.dll code patch tests ---- */

static void test_cp_find_all_counts_and_offsets(void)
{
    const uint8_t hay[] = {0x01, 0xAA, 0xBB, 0x02, 0xAA, 0xBB, 0xAA, 0xBB, 0x03};
    const uint8_t pat[] = {0xAA, 0xBB};
    size_t        offs[4] = {0};
    size_t        n = cp_find_all(hay, sizeof(hay), pat, sizeof(pat), offs, 4);
    CHECK(n == 3, "expected 3 matches, got %u", (unsigned)n);
    CHECK(offs[0] == 1 && offs[1] == 4 && offs[2] == 6, "unexpected offsets %u %u %u",
          (unsigned)offs[0], (unsigned)offs[1], (unsigned)offs[2]);

    /* More matches than slots: the count is still the real total. */
    n = cp_find_all(hay, sizeof(hay), pat, sizeof(pat), offs, 1);
    CHECK(n == 3, "expected total 3 with 1 slot, got %u", (unsigned)n);

    /* Overlapping candidates are counted once. */
    const uint8_t aaa[] = {0xAA, 0xAA, 0xAA, 0xAA};
    const uint8_t aa[] = {0xAA, 0xAA};
    n = cp_find_all(aaa, sizeof(aaa), aa, sizeof(aa), NULL, 0);
    CHECK(n == 2, "expected 2 non-overlapping matches, got %u", (unsigned)n);

    /* Degenerate inputs. */
    CHECK(cp_find_all(hay, sizeof(hay), pat, 0, NULL, 0) == 0, "empty pattern must not match");
    CHECK(cp_find_all(pat, sizeof(pat), hay, sizeof(hay), NULL, 0) == 0,
          "pattern longer than haystack must not match");
    CHECK(cp_find_all(NULL, 10, pat, sizeof(pat), NULL, 0) == 0, "NULL haystack must not match");
}

static void test_server_code_patch_table_is_valid(void)
{
    int n = 0;
    for (const code_patch_t *p = server_code_patches; p->name; p++, n++)
    {
        CHECK(cp_patch_is_valid(p), "patch %s is not valid", p->name);
    }
    CHECK(n == 2, "expected 2 patches, got %d", n);

    int g = 0;
    for (const code_patch_t *p = game_code_patches; p->name; p++, g++)
    {
        CHECK(cp_patch_is_valid(p), "game patch %s is not valid", p->name);
    }
    CHECK(g == 1, "expected 1 game patch, got %d", g);

    code_patch_t bad = server_code_patches[0];
    bad.patch_offset = bad.pattern_len; /* write would leave the match */
    CHECK(!cp_patch_is_valid(&bad), "out-of-range write must be rejected");
}

/* Builds a writable fake .text with `copies` instances of a patch's pattern
 * spread through filler bytes. Returns the page (caller frees). */
static BYTE *make_fake_text(const code_patch_t *p, int copies, size_t *size)
{
    *size = 4096;
    BYTE *text = (BYTE *)VirtualAlloc(NULL, *size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READ);
    if (!text)
        return NULL;
    DWORD old;
    VirtualProtect(text, *size, PAGE_READWRITE, &old);
    memset(text, 0xCC, *size);
    for (int i = 0; i < copies; i++)
        memcpy(text + 100 + (size_t)i * 300, p->pattern, p->pattern_len);
    VirtualProtect(text, *size, PAGE_EXECUTE_READ, &old);
    return text;
}

static void check_patch_table_on_fake_text(const code_patch_t *table)
{
    for (const code_patch_t *p = table; p->name; p++)
    {
        size_t size = 0;
        BYTE  *text = make_fake_text(p, (int)p->expected_count, &size);
        CHECK(text != NULL, "VirtualAlloc failed");
        if (!text)
            return;

        size_t written = apply_code_patch(p, text, size, text, "test");
        CHECK(written == p->expected_count, "%s: wrote %u sites, expected %u", p->name,
              (unsigned)written, (unsigned)p->expected_count);
        for (size_t i = 0; i < p->expected_count; i++)
        {
            const BYTE *site = text + 100 + i * 300 + p->patch_offset;
            CHECK(memcmp(site, p->replacement, p->replacement_len) == 0, "%s: site %u not patched",
                  p->name, (unsigned)i);
        }
        /* Already patched: the pattern is gone, a second run changes nothing. */
        CHECK(apply_code_patch(p, text, size, text, "test") == 0, "%s: second run must be a no-op",
              p->name);
        VirtualFree(text, 0, MEM_RELEASE);
    }
}

static void test_apply_code_patch_writes_each_expected_site(void)
{
    check_patch_table_on_fake_text(server_code_patches);
    check_patch_table_on_fake_text(game_code_patches);
}

static void test_apply_code_patch_skips_on_unexpected_count(void)
{
    const code_patch_t *p = &server_code_patches[0]; /* RECVFIX expects exactly 1 */
    size_t              size = 0;
    BYTE               *text = make_fake_text(p, 2, &size);
    CHECK(text != NULL, "VirtualAlloc failed");
    if (!text)
        return;
    CHECK(apply_code_patch(p, text, size, text, "test") == 0, "two matches must not be patched");
    CHECK(memcmp(text + 100, p->pattern, p->pattern_len) == 0, "first site was modified");
    CHECK(memcmp(text + 400, p->pattern, p->pattern_len) == 0, "second site was modified");
    VirtualFree(text, 0, MEM_RELEASE);
}

static void test_apply_code_patch_honours_opt_out(void)
{
    const code_patch_t *p = &server_code_patches[0];
    size_t              size = 0;
    BYTE               *text = make_fake_text(p, 1, &size);
    CHECK(text != NULL, "VirtualAlloc failed");
    if (!text)
        return;
    SetEnvironmentVariableA(p->opt_out_env, "0");
    CHECK(apply_code_patch(p, text, size, text, "test") == 0, "opt-out must skip the patch");
    CHECK(memcmp(text + 100, p->pattern, p->pattern_len) == 0, "site modified despite opt-out");
    SetEnvironmentVariableA(p->opt_out_env, NULL);
    VirtualFree(text, 0, MEM_RELEASE);
}

/* ---- Real server.dll fixture tests ---- */

/* Code patches against a real loaded server.dll: every pattern occurs exactly
 * as often as expected in its .text section, and applying them rewrites
 * those sites. The image is this test's private copy. */
static void check_code_patches_on_image(HMODULE h, size_t image_size)
{
    if (image_size == 0)
        return;

    HMODULE saved_dll = g_hServerDll;
    size_t  saved_size = g_server_size;
    g_hServerDll = h;
    g_server_size = image_size;

    BYTE  *text = NULL;
    size_t text_size = 0;
    CHECK(find_server_text_section(&text, &text_size) == TRUE, ".text section not found");
    if (text)
    {
        for (const code_patch_t *p = server_code_patches; p->name; p++)
        {
            size_t n = cp_find_all(text, text_size, p->pattern, p->pattern_len, NULL, 0);
            printf("    %s: %u site(s)\n", p->name, (unsigned)n);
            CHECK(n == p->expected_count, "%s: found %u sites, expected %u", p->name, (unsigned)n,
                  (unsigned)p->expected_count);
            CHECK(apply_code_patch(p, text, text_size, (const BYTE *)h, "server.dll") ==
                      p->expected_count,
                  "%s: not applied to the real image", p->name);
        }
    }

    g_hServerDll = saved_dll;
    g_server_size = saved_size;
}

/* Looks up a hash in known_versions[]. Returns matching entry or NULL. */
static const server_version_info_t *lookup_known_version(const char *hash)
{
    for (int i = 0; known_versions[i].sha256_hash != NULL; i++)
    {
        if (strcmp(hash, known_versions[i].sha256_hash) == 0)
            return &known_versions[i];
    }
    return NULL;
}

/* Runs all four real-DLL checks against a single fixture: hash matches a
 * known_versions[] entry, pattern matcher reports the expected RVA, prologue
 * heuristic accepts the real bytes at that RVA, and the pattern occurs
 * exactly once in the loaded image. */
static void run_fixture_tests(const wchar_t *fixture_path)
{
    char fixture_path_a[MAX_PATH] = {0};
    WideCharToMultiByte(CP_ACP, 0, fixture_path, -1, fixture_path_a, sizeof(fixture_path_a), NULL,
                        NULL);
    printf("  fixture: %s\n", fixture_path_a);

    char hash[SHA256_HEX_SIZE] = {0};
    CHECK(calculate_file_sha256(fixture_path, hash, sizeof(hash)) == TRUE, "hash failed");
    CHECK(is_lowercase_hex_64(hash), "hash not 64 lowercase hex chars: %s", hash);

    const server_version_info_t *v = lookup_known_version(hash);
    CHECK(v != NULL, "hash %s does not match any known_versions[] entry", hash);
    if (!v)
        return;
    printf("    matched: %s (expected RVA 0x%X)\n", v->version_name, (unsigned)v->target_rva);

    HMODULE h = LoadLibraryW(fixture_path);
    CHECK(h != NULL, "LoadLibraryW failed: %lu", GetLastError());
    if (!h)
        return;

    /* Pattern matcher returns the expected RVA for this version. */
    DWORD                rva = 0;
    PATTERN_MATCH_RESULT r = find_srv_gameStreamReader_by_pattern(h, &rva);
    CHECK(r == PATTERN_MATCH_SUCCESS, "pattern matcher returned %d (%s)", (int)r,
          pattern_match_result_to_string(r));
    CHECK(rva == v->target_rva, "RVA mismatch: got 0x%X, expected 0x%X", (unsigned)rva,
          (unsigned)v->target_rva);

    /* Prologue heuristic accepts the real bytes at the known RVA. */
    MODULEINFO mi = {0};
    CHECK(GetModuleInformation(GetCurrentProcess(), h, &mi, sizeof(mi)) != 0,
          "GetModuleInformation failed: %lu", GetLastError());
    if (mi.SizeOfImage > 0)
    {
        BOOL ok = validate_function_prologue((const unsigned char *)mi.lpBaseOfDll, v->target_rva,
                                             mi.SizeOfImage);
        CHECK(ok == TRUE, "prologue validation failed at RVA 0x%X", (unsigned)v->target_rva);
    }

    /* Uniqueness: pattern occurs exactly once. */
    const unsigned char mask[] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF,
    };
    if (mi.SizeOfImage > 0)
    {
        const unsigned char *base = (const unsigned char *)mi.lpBaseOfDll;
        size_t               size = mi.SizeOfImage;
        long                 first =
            find_pattern_in_memory(base, size, SRV_PATTERN_BYTES, mask, sizeof(SRV_PATTERN_BYTES));
        CHECK(first >= 0, "first match not found");
        if (first >= 0)
        {
            long step = first + 1;
            long second = find_pattern_in_memory(base + step, size - step, SRV_PATTERN_BYTES, mask,
                                                 sizeof(SRV_PATTERN_BYTES));
            CHECK(second == -1, "pattern matched more than once (second hit at +0x%lX)",
                  first + 1 + second);
        }
    }

    check_code_patches_on_image(h, mi.SizeOfImage);

    FreeLibrary(h);
}

/* Enumerates server*.dll in repo root and runs the fixture tests for each.
 * This lets us cover the Steam build, the GOG build, and any future variant
 * simply by dropping the file next to the test binary. */
static void test_real_server_dll_fixtures(void)
{
    WIN32_FIND_DATAW fd;
    HANDLE           hf = FindFirstFileW(L"server*.dll", &fd);
    if (hf == INVALID_HANDLE_VALUE)
    {
        printf("  SKIP (no server*.dll fixtures)\n");
        return;
    }

    int seen = 0;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        run_fixture_tests(fd.cFileName);
        seen++;
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);

    if (seen == 0)
        printf("  SKIP (no server*.dll fixtures)\n");
}

/* Negative control: a totally unrelated system DLL must not match the
 * srv_gameStreamReader pattern. Proves the pattern is specific. */
static void test_pattern_matcher_does_not_match_unrelated_dll(void)
{
    HMODULE h = LoadLibraryW(L"ntdll.dll");
    CHECK(h != NULL, "LoadLibraryW(ntdll) failed: %lu", GetLastError());
    if (!h)
        return;

    DWORD                rva = 0xDEADBEEF;
    PATTERN_MATCH_RESULT r = find_srv_gameStreamReader_by_pattern(h, &rva);
    CHECK(r != PATTERN_MATCH_SUCCESS, "unexpected match in ntdll at RVA 0x%X", (unsigned)rva);
    CHECK(rva == 0, "rva should be zeroed on failure, got 0x%X", (unsigned)rva);

    /* Do NOT FreeLibrary(ntdll): handle is shared system-wide. */
}

/* Copies a real server*.dll fixture from the cwd to <exe dir>\Server\server.dll
 * so the documented default location resolves there. Returns FALSE (skip) when
 * no fixture is present or staging fails. */
static BOOL stage_default_server_copy(char *out_copy_path, size_t out_size)
{
    WIN32_FIND_DATAW fd;
    HANDLE           hf = FindFirstFileW(L"server*.dll", &fd);
    if (hf == INVALID_HANDLE_VALUE)
        return FALSE;
    wchar_t fixture_name[MAX_PATH];
    wcsncpy(fixture_name, fd.cFileName, MAX_PATH - 1);
    fixture_name[MAX_PATH - 1] = L'\0';
    FindClose(hf);

    char exe_path[MAX_PATH];
    if (GetModuleFileNameA(NULL, exe_path, sizeof(exe_path)) == 0)
        return FALSE;
    char *sep = strrchr(exe_path, '\\');
    if (!sep)
        sep = strrchr(exe_path, '/');
    if (!sep)
        return FALSE;
    *(sep + 1) = '\0';

    char server_dir[MAX_PATH];
    int  n = snprintf(server_dir, sizeof(server_dir), "%sServer", exe_path);
    if (n < 0 || (size_t)n >= sizeof(server_dir))
        return FALSE;
    CreateDirectoryA(server_dir, NULL); /* ok when it already exists */

    n = snprintf(out_copy_path, out_size, "%s\\server.dll", server_dir);
    if (n < 0 || (size_t)n >= out_size)
        return FALSE;

    wchar_t copy_w[MAX_PATH];
    MultiByteToWideChar(CP_ACP, 0, out_copy_path, -1, copy_w, MAX_PATH);
    return CopyFileW(fixture_name, copy_w, FALSE) != 0;
}

/* Documented contract (docs/configuration.md): an unusable configured
 * ServerPath (here: absolute, rejected by is_safe_server_path) must fall back
 * to the default Server\server.dll location next to the module instead of
 * failing initialization. */
static void test_init_server_module_falls_back_to_default(void)
{
    char copy_path[MAX_PATH];
    if (!stage_default_server_copy(copy_path, sizeof(copy_path)))
    {
        printf("  SKIP (no server*.dll fixtures)\n");
        return;
    }

    char ini_contents[MAX_PATH + 64];
    snprintf(ini_contents, sizeof(ini_contents), "[Network]\r\nServerPath=\"%s\"\r\n", copy_path);
    char ini_path[MAX_PATH];
    CHECK(write_ini_next_to_exe(ini_contents, ini_path, sizeof(ini_path)) == TRUE,
          "could not write game.ini");

    HMODULE saved_module = g_hModule;
    g_hModule = GetModuleHandleA(NULL);

    CHECK(init_server_module() == TRUE,
          "init_server_module should succeed via default-path fallback");
    CHECK(g_hServerDll != NULL, "expected server module loaded after fallback");
    CHECK(g_server_rva != 0, "expected nonzero RVA after fallback");

    reset_server_globals();
    g_hModule = saved_module;
    CHECK(g_hServerDll == NULL && g_server_rva == 0, "expected globals reset");

    DeleteFileA(ini_path);
    DeleteFileA(copy_path);
    char *sep = strrchr(copy_path, '\\');
    if (!sep)
        sep = strrchr(copy_path, '/');
    if (sep)
    {
        *sep = '\0';
        RemoveDirectoryA(copy_path); /* remove the staged Server dir */
    }
}

/* ---- Rate-limited logging gate ---- */

/* Points g_logctx at the NUL device so gated logging paths run fully
 * initialized without creating artifacts next to the test binary. The
 * critical section is deliberately never deleted by close_logging, so this
 * must only initialize when not already initialized. */
static void open_null_log_once(void)
{
    if (g_logctx.critical_section_initialized)
        return;
    InitializeCriticalSection(&g_logctx.critical_section);
    g_logctx.log_file =
        CreateFileW(L"\\\\.\\NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (g_logctx.log_file != INVALID_HANDLE_VALUE)
        g_logctx.critical_section_initialized = true;
}

/* gate: NULL keys are refused outright, initialized or not. */
static void test_rate_gate_rejects_null_key(void)
{
    CHECK(log_msg_rate_gate(NULL) == false, "NULL key must be refused");
}

/* gate: a key's first use passes (fresh slot, empty uptime-based window),
 * the immediate repeat is suppressed, and a second key passes independently.
 * This is the contract hook_recv relies on to skip its ioctlsocket probe. */
static void test_rate_gate_admits_then_suppresses(void)
{
    open_null_log_once();
    CHECK(g_logctx.critical_section_initialized == true, "NUL log device unavailable");

    CHECK(log_msg_rate_gate("gate_test_k1") == true, "first use of a key must pass");
    CHECK(log_msg_rate_gate("gate_test_k1") == false,
          "immediate repeat within the interval must be suppressed");
    CHECK(log_msg_rate_gate("gate_test_k2") == true, "a second key must pass independently");
    CHECK(log_msg_rate_gate("gate_test_k1") == false,
          "suppression must persist across interleaved keys");
}

/* A record whose body fills the 2048-byte log buffer exactly (26-byte
 * timestamp + 2021 body bytes = 2047 = buffer size - 1) must still be
 * written with its trailing newline: there the exact-fit path swaps the
 * terminating NUL for '\n' instead of dropping the terminator, which would
 * merge this record with the next one in hook_log.txt. */
static void test_log_msg_exact_fit_line_terminated(void)
{
    open_null_log_once();
    CHECK(g_logctx.critical_section_initialized == true, "NUL log device unavailable");

    wchar_t path[MAX_PATH];
    CHECK(make_temp_path(path, MAX_PATH) == TRUE, "could not make temp log path");
    HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(h != INVALID_HANDLE_VALUE, "could not create temp log file");
    if (h == INVALID_HANDLE_VALUE)
    {
        DeleteFileW(path);
        return;
    }

    HANDLE saved_file = g_logctx.log_file;
    UINT32 saved_count = g_logctx.log_line_count;
    g_logctx.log_file = h;
    g_logctx.log_line_count = 0;

    /* Far past the ~2022-char body capacity: forces truncation to an
     * exact-fit record. */
    char big[4096];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    log_msg("%s", big); /* exact-fit record: 26 + 2021 body + '\n' = 2048 bytes */
    log_msg("next");    /* must start on its own line: 26 + 4 + '\n' = 31 bytes */

    g_logctx.log_file = saved_file;
    g_logctx.log_line_count = saved_count;
    CloseHandle(h); /* closing flushes pending writes */

    HANDLE rh = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                            OPEN_EXISTING, 0, NULL);
    if (rh == INVALID_HANDLE_VALUE)
    {
        DeleteFileW(path);
        CHECK(FALSE, "could not reopen temp log file");
        return;
    }
    char  contents[8192];
    DWORD read_len = 0;
    BOOL  read_ok = ReadFile(rh, contents, sizeof(contents), &read_len, NULL);
    CloseHandle(rh);
    DeleteFileW(path);
    CHECK(read_ok && read_len > 0, "could not read back log contents");

    CHECK(read_len == 2079, "expected 2079 bytes (2048 + 31), got %lu", (unsigned long)read_len);
    int newlines = 0;
    for (DWORD i = 0; i < read_len; i++)
        if (contents[i] == '\n')
            newlines++;
    CHECK(newlines == 2, "expected 2 newline-terminated records, got %d", newlines);
    CHECK(read_len > 0 && contents[read_len - 1] == '\n', "the final record must end its own line");
}

/* ---- TOCTOU pre/post hash comparison ---- */

/* The mismatch gate must compare pre against post (a self-comparison can
 * never fire, which would silently disable the replacement detection). */
static void test_server_hash_mismatch_compares_pre_and_post(void)
{
    const char h1[SHA256_HEX_SIZE] =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const char h2[SHA256_HEX_SIZE] =
        "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
    CHECK(server_hash_mismatch(h1, h1) == FALSE, "identical hashes must not mismatch");
    CHECK(server_hash_mismatch(h1, h2) == TRUE, "differing hashes must report a mismatch");
}

/* An empty side means that hash is unavailable; absence cannot be evidence
 * of tampering, so the gate stays open. */
static void test_server_hash_mismatch_ignores_missing_hashes(void)
{
    const char h1[SHA256_HEX_SIZE] =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const char empty[SHA256_HEX_SIZE] = "";
    CHECK(server_hash_mismatch(empty, h1) == FALSE, "missing pre-hash must not mismatch");
    CHECK(server_hash_mismatch(h1, empty) == FALSE, "missing post-hash must not mismatch");
    CHECK(server_hash_mismatch(empty, empty) == FALSE, "both hashes missing must not mismatch");
}

int main(void)
{
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        fprintf(stderr, "WSAStartup failed: %d\n", WSAGetLastError());
        return 1;
    }

    RUN(test_recv_wouldblock_returns_zero);
    RUN(test_recv_passes_data_through);
    RUN(test_recv_graceful_close_passthrough_repeated);
    RUN(test_recv_propagates_other_errors);
    RUN(test_send_retries_then_succeeds);
    RUN(test_send_handles_partial_sends);
    RUN(test_send_zero_length_noop_returns_zero);
    RUN(test_send_connreset_returns_partial);
    RUN(test_send_connaborted_zero_progress);
    RUN(test_send_zero_indicates_closed);
    RUN(test_send_retry_counter_resets);
    RUN(test_send_max_retries_zero_progress_returns_timeout);
    RUN(test_send_max_retries_keeps_partial_progress);
    RUN(test_send_non_server_passthrough);
    RUN(test_nodelay_skipped_when_fix_inactive);
    RUN(test_recv_non_server_passthrough);

    RUN(test_srv_null_ctx_returns_minus_one);
    RUN(test_srv_negative_ctx_e_is_zeroed);
    RUN(test_srv_negative_return_is_zeroed);
    RUN(test_srv_clean_passes_through);

    RUN(test_pattern_finds_exact_match);
    RUN(test_pattern_returns_minus_one_when_absent);
    RUN(test_pattern_mask_ignores_wildcards);
    RUN(test_pattern_matches_at_region_edges);
    RUN(test_pattern_rejects_when_haystack_too_small);
    RUN(test_pattern_rejects_null_args);

    RUN(test_validate_accepts_in_bounds_prologue);
    RUN(test_validate_rejects_missing_push_ecx);
    RUN(test_validate_rejects_jz_out_of_bounds);
    RUN(test_validate_rejects_jnz_out_of_bounds);
    RUN(test_validate_rejects_negative_jump_targets);
    RUN(test_validate_rejects_when_too_close_to_end);
    RUN(test_validate_rejects_rva_offset_near_uint32_max);

    RUN(test_scan_accepts_first_valid_skips_earlier_invalid);
    RUN(test_scan_reports_validation_failed_when_all_rejected);
    RUN(test_scan_reports_not_found_without_occurrences);

    RUN(test_sha256_deterministic_and_collision_free_for_distinct_inputs);
    RUN(test_sha256_empty_file);
    RUN(test_sha256_fips_known_answers);
    RUN(test_sha256_missing_file_returns_false);
    RUN(test_sha256_undersized_buffer_returns_false);
    RUN(test_known_versions_table_entries_are_wellformed);
    RUN(test_real_server_dll_fixtures);
    RUN(test_pattern_matcher_does_not_match_unrelated_dll);
    RUN(test_init_server_module_falls_back_to_default);
    RUN(test_server_hash_mismatch_compares_pre_and_post);
    RUN(test_server_hash_mismatch_ignores_missing_hashes);

    RUN(test_ini_returns_unquoted_path);
    RUN(test_ini_strips_surrounding_quotes);
    RUN(test_ini_missing_key_returns_null);
    RUN(test_ini_missing_file_returns_null);
    RUN(test_ini_null_module_returns_null);
    RUN(test_ini_prefers_serverpath_key);
    RUN(test_ini_empty_quoted_value_returns_null);
    RUN(test_ini_empty_legacy_key_returns_null);
    RUN(test_ini_empty_serverpath_falls_back_to_server_key);
    RUN(test_is_safe_server_path_rejects_absolute_and_traversal);
    RUN(test_path_is_within_dir_requires_separator);

    RUN(test_rate_gate_rejects_null_key);
    RUN(test_rate_gate_admits_then_suppresses);
    RUN(test_log_msg_exact_fit_line_terminated);

    RUN(test_sleep_thunk_found_in_well_formed_image);
    RUN(test_sleep_thunk_matches_dll_name_case_insensitively);
    RUN(test_sleep_thunk_rejects_other_dll);
    RUN(test_sleep_thunk_rejects_unterminated_import_name);
    RUN(test_sleep_thunk_rejects_unterminated_dll_name);
    RUN(test_sleep_thunk_rejects_rva_past_module_end);
    RUN(test_sleep_thunk_sentinel_outside_view_returns_null);
    RUN(test_sleep_thunk_rejects_e_lfanew_wrap);
    RUN(test_sleep_thunk_rejects_import_dir_wrap);

    RUN(test_cp_find_all_counts_and_offsets);
    RUN(test_server_code_patch_table_is_valid);
    RUN(test_apply_code_patch_writes_each_expected_site);
    RUN(test_apply_code_patch_skips_on_unexpected_count);
    RUN(test_apply_code_patch_honours_opt_out);

    WSACleanup();

    if (g_failures == 0)
    {
        printf("\nAll tests passed.\n");
        return 0;
    }
    printf("\n%d test assertion(s) failed.\n", g_failures);
    return 1;
}
