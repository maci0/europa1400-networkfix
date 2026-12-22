#include "code_patches.h"

#include <string.h>

/*
 * RECVFIX: uninitialized byte count in server.dll's receive routine.
 *
 * The receive routine (0x10009AC0 in the German Steam build) reads each
 * message in two steps: the 3-byte header (type + uint16 total length), then
 * the payload. The number of bytes already received is kept in a uint16
 * counter at conn+0x14A. In C terms it does roughly:
 *
 *     int n;                                  // never initialized
 *     if (conn->received < 3) {
 *         n = recv(sock, buf + received, 3 - received, 0);
 *         ...
 *     }
 *     conn->received += n;                    // BUG when received >= 3
 *     n = recv(sock, buf + received, conn->length - conn->received, 0);
 *
 * When the header arrived in an earlier call (the payload was split across
 * TCP reads), the header step is skipped and `n` is read from a stack slot
 * that still holds the connection pointer:
 *
 *     10009B28  8B 44 24 0C        mov  eax, [esp+0Ch]
 *     10009B2C  66 01 86 4A 01 00  add  word [esi+14Ah], ax
 *
 * The low 16 bits of the connection address get added to the counter, the
 * remaining length becomes negative and recv() fails with WSAEFAULT (10014),
 * which closes the connection. For connection slot 1 of the German Steam
 * build the added value is 0xF944, which reproduces the observed recv lengths
 * of -63672 and -63788 exactly (140 and 24 bytes left of a message).
 *
 * The fix replaces the load with `xor eax, eax` (n = 0), so the counter stays
 * correct and the routine simply continues with the payload.
 */
static const uint8_t recvfix_pattern[] = {
    0x8B, 0x44, 0x24, 0x0C,                  /* mov eax, [esp+0Ch]        */
    0x66, 0x01, 0x86, 0x4A, 0x01, 0x00, 0x00 /* add word [esi+14Ah], ax   */
};
static const uint8_t recvfix_replacement[] = {
    0x31, 0xC0, /* xor eax, eax */
    0x90, 0x90  /* nop; nop     */
};

/*
 * IDLETIMEOUT: 5-minute idle disconnect.
 *
 * Each connection stores a deadline of GetTickCount() + 300000 ms (0x493E0),
 * refreshed on every completed receive or send. The deadline is only checked
 * when recv() returns 0. In the unpatched game an idle socket returns
 * SOCKET_ERROR/WSAEWOULDBLOCK, so the check never runs. networkfix turns
 * WSAEWOULDBLOCK into a 0-byte receive, which makes the check live: when the
 * host neither receives from nor sends to a client for 5 minutes (for example
 * while players wait at the change of year) the connection is closed.
 *
 *     add eax, 493E0h   ; 05 E0 93 04 00  (3 sites: connect, recv, send)
 *
 * The fix raises the limit to 30 minutes. Real disconnects are still detected
 * right away because they surface as WSAECONNRESET / WSAECONNABORTED.
 */
static const uint8_t idletimeout_pattern[] = {0x05, 0xE0, 0x93, 0x04, 0x00}; /* add eax, 300000 */
static const uint8_t idletimeout_replacement[] = {0x40, 0x77, 0x1B, 0x00};   /* 1800000 (LE)   */

const code_patch_t   server_code_patches[] = {
    {"RECVFIX", "NETWORKFIX_RECVFIX", recvfix_pattern, sizeof(recvfix_pattern), 0,
     recvfix_replacement, sizeof(recvfix_replacement), 1},
    {"IDLETIMEOUT", "NETWORKFIX_IDLETIMEOUT", idletimeout_pattern, sizeof(idletimeout_pattern), 1,
     idletimeout_replacement, sizeof(idletimeout_replacement), 3},
    {NULL, NULL, NULL, 0, 0, NULL, 0, 0} // Sentinel
};

size_t cp_find_all(const uint8_t *hay, size_t hay_len, const uint8_t *pat, size_t pat_len,
                   size_t *offsets, size_t max_offsets)
{
    if (!hay || !pat || pat_len == 0 || pat_len > hay_len)
        return 0;

    size_t count = 0;
    size_t i = 0;
    while (i + pat_len <= hay_len)
    {
        if (hay[i] == pat[0] && memcmp(hay + i, pat, pat_len) == 0)
        {
            if (offsets && count < max_offsets)
                offsets[count] = i;
            count++;
            i += pat_len; // non-overlapping
        }
        else
        {
            i++;
        }
    }
    return count;
}

int cp_patch_is_valid(const code_patch_t *patch)
{
    if (!patch || !patch->name || !patch->pattern || !patch->replacement)
        return 0;
    if (patch->pattern_len == 0 || patch->replacement_len == 0)
        return 0;
    if (patch->expected_count == 0 || patch->expected_count > CODE_PATCH_MAX_SITES)
        return 0;
    /* The write must stay inside the matched bytes. */
    if (patch->patch_offset > patch->pattern_len ||
        patch->replacement_len > patch->pattern_len - patch->patch_offset)
        return 0;
    return 1;
}
