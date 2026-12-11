/*
 * hakuX HLE — debug probes on title code (probe.h).
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/core/probe.h"
#include "hw/xbox/hle/host.h"
#include "hw/xbox/hle/prop.h"
#include "native/cpu/cpu.h"
#include "hw/xbox/hle/core/xmv_ffmpeg.h"

#include <time.h>

#define MAX_PROBES 8

/* KOTOR's VLC bit-reader. This exact function is a hot inner helper in
 * the supplied LA-003 XBE. The native replacement below is opt-in and only
 * accepted when the executable bytes match this revision. */
#define KOTOR_XMV_VLC_ENTRY 0x00365d95u
/* XMV video frame packet decoder call, whose callee is the WMV2 decode path. */
#define KOTOR_XMV_FRAME_CALL 0x003622f1u

static bool in_code(uint32_t va);

static struct {
    uint32_t va, first;
    uint64_t hits;
} g_probe[MAX_PROBES];

/* KOTOR's XMV source callback: the indirect call and its return address in
 * the XMV section of the supplied LA-003 XBE. The hook pair times only the
 * callback itself, not the decoder's surrounding packet processing. */
#define KOTOR_XMV_SOURCE_CALL 0x00362054u
#define KOTOR_XMV_SOURCE_RET  0x00362057u

typedef struct XmvTrace {
    uint32_t tid;
    bool used, active;
    uint64_t start_ns, calls, total_ns, max_ns, total_bytes;
    uint64_t empty_returns, error_returns, nested_entries;
    uint32_t callback, context;
    uint32_t last_status, last_bytes, last_buffer;
} XmvTrace;

static XmvTrace g_xmv_trace[8];

#ifdef __ANDROID__
static bool xmv_vlc_fastpath_enabled(void)
{
    static unsigned polls;
    static bool enabled;
    if ((polls++ & 63u) == 0) {
        char v[PROP_VALUE_MAX] = "";
        hle_prop_get("debug.hakux.xmvfastpath", v);
        enabled = !strcmp(v, "1");
    }
    return enabled;
}

static bool g_xmv_vlc_site_checked;
static bool g_xmv_vlc_site_verified;
static uint64_t g_xmv_vlc_verified_title_fp;

static bool xmv_vlc_fastpath_site(uint32_t va)
{
    if (va != KOTOR_XMV_VLC_ENTRY || g_hle.title.xbe.title_id != 0x4c410003u ||
        !xmv_vlc_fastpath_enabled()) {
        return false;
    }

    /* Re-check once if a different XBE is loaded into the same process. */
    if (g_xmv_vlc_verified_title_fp != g_hle.title.fp) {
        g_xmv_vlc_verified_title_fp = g_hle.title.fp;
        g_xmv_vlc_site_checked = false;
        g_xmv_vlc_site_verified = false;
    }
    if (g_xmv_vlc_site_checked) {
        return g_xmv_vlc_site_verified;
    }
    g_xmv_vlc_site_checked = true;

    /* push ebx; push esi; push edi; mov esi,edx; push ecx; ... */
    static const uint8_t signature[] = {
        0x53, 0x56, 0x57, 0x8b, 0xf2, 0x51, 0x8b, 0x79, 0x08, 0x8b, 0x59, 0x04,
        0x8b, 0x11, 0x0f, 0xb7, 0x0e, 0x83, 0xe1, 0x0f, 0x8a, 0xe9, 0x85, 0xdb,
        0x7f, 0x08, 0x8b, 0x17, 0x83, 0xc7, 0x04, 0x83, 0xc3, 0x20, 0x3a, 0xd9,
    };
    uint8_t actual[sizeof(signature)];
    g_xmv_vlc_site_verified =
        !hle_va_rw(va, actual, sizeof(actual), false) && !memcmp(actual, signature, sizeof(actual));
    return g_xmv_vlc_site_verified;
}

static bool xmv_ffmpeg_fastpath_enabled(void)
{
    static unsigned polls;
    static bool enabled;
    if ((polls++ & 63u) == 0) {
        char v[PROP_VALUE_MAX] = "";
        hle_prop_get("debug.hakux.xmvffmpeg", v);
        enabled = !strcmp(v, "1");
    }
    return enabled;
}

static bool g_xmv_frame_site_checked;
static bool g_xmv_frame_site_verified;
static uint64_t g_xmv_frame_verified_title_fp;

/* The LA-003 packet loop extracts the XMV video frame header at 003622c4:
 * timestamp = header >> 17, byte count = (header & 0x1ffff) * 4 + 4.
 * It stores those values and the frame-data pointer in the decoder context,
 * pushes that context, then calls 00364c36 at 003622f1. Its caller consumes
 * the entire frame packet from [ebp+8] and does not clean the pushed context,
 * so the decoder's return convention is ret 4. */
static bool xmv_frame_fastpath_site(uint32_t va)
{
    if (va != KOTOR_XMV_FRAME_CALL || g_hle.title.xbe.title_id != 0x4c410003u ||
        !xmv_ffmpeg_fastpath_enabled()) {
        return false;
    }

    if (g_xmv_frame_verified_title_fp != g_hle.title.fp) {
        g_xmv_frame_verified_title_fp = g_hle.title.fp;
        g_xmv_frame_site_checked = false;
        g_xmv_frame_site_verified = false;
    }
    if (g_xmv_frame_site_checked) {
        return g_xmv_frame_site_verified;
    }
    g_xmv_frame_site_checked = true;

    /* call 00364c36: exact LA-003 call displacement at the video-frame site. */
    static const uint8_t signature[] = {0xE8, 0x40, 0x29, 0x00, 0x00};
    uint8_t actual[sizeof(signature)];
    g_xmv_frame_site_verified =
        !hle_va_rw(va, actual, sizeof(actual), false) && !memcmp(actual, signature, sizeof(actual));
    return g_xmv_frame_site_verified;
}

static bool xmv_frame_fastpath(const HleCpu *c, NcFrame *f)
{
    if (c->eip != KOTOR_XMV_FRAME_CALL ||
        g_hle.title.xbe.title_id != 0x4c410003u ||
        g_xmv_frame_verified_title_fp != g_hle.title.fp ||
        !g_xmv_frame_site_verified) {
        return false;
    }

    /* The callsite has pushed ESI as its sole stack argument. Do not alter
     * guest execution unless the active XMV's native decoder supplied a frame. */
    uint32_t context = 0;
    if (hle_va_rw(c->regs[R_ESP], &context, sizeof(context), false) ||
        context != c->regs[R_ESI]) {
        return false;
    }
    if (hle_xmv_ffmpeg_player_decode_next() != 1) {
        return false;
    }

    /* Emulate the matched callee's RET 4 at the call instruction: the call
     * itself has not pushed a return address yet, so only the pushed ESI
     * argument is removed. The caller then advances by its untouched frame
     * byte count in [ebp+8], preserving packet timing and stream accounting. */
    nc_frame_set_gpr(f, R_ESP, c->regs[R_ESP] + 4u);
    nc_frame_set_eip(f, c->eip + 5u);

    static bool logged;
    if (!logged) {
        logged = true;
        hle_log("hakuX-hle-xmv", "native FFmpeg WMV2 frame path active at 003622f1 (LA-003)");
    }
    return true;
}
typedef struct XmvBitReader {
    uint32_t bit_buffer;
    uint32_t bits_left;
    uint32_t cursor;
} XmvBitReader;

/* A VLC symbol touches the bitstream and one or two VLC table pages. Cache
 * direct host views for this one helper call instead of walking the guest
 * page table through hle_va_rw() for every 16-bit lookup. */
#define XMV_PAGE_CACHE_SLOTS 8u
typedef struct XmvPageCache {
    uint32_t va[XMV_PAGE_CACHE_SLOTS];
    uint8_t *host[XMV_PAGE_CACHE_SLOTS];
    unsigned replace;
} XmvPageCache;

static uint8_t *xmv_cached_page(XmvPageCache *cache, uint32_t va)
{
    const uint32_t page_va = va & ~(HLE_PAGE_SIZE - 1u);
    for (unsigned i = 0; i < XMV_PAGE_CACHE_SLOTS; i++) {
        if (cache->host[i] && cache->va[i] == page_va) {
            return cache->host[i];
        }
    }

    uint8_t *host = hle_va_page_ptr(page_va);
    if (!host) {
        return NULL;
    }
    const unsigned slot = cache->replace++ & (XMV_PAGE_CACHE_SLOTS - 1u);
    cache->va[slot] = page_va;
    cache->host[slot] = host;
    return host;
}

static bool xmv_read_bytes(XmvPageCache *cache, uint32_t va, void *dst, size_t size)
{
    if (size && size <= HLE_PAGE_SIZE &&
        (va & (HLE_PAGE_SIZE - 1u)) <= HLE_PAGE_SIZE - size) {
        uint8_t *page = xmv_cached_page(cache, va);
        if (page) {
            memcpy(dst, page + (va & (HLE_PAGE_SIZE - 1u)), size);
            return true;
        }
    }
    return hle_va_rw(va, dst, size, false) == 0;
}

static bool xmv_read_u16(XmvPageCache *cache, uint32_t va, uint16_t *value)
{
    return xmv_read_bytes(cache, va, value, sizeof(*value));
}

static bool xmv_read_u32(XmvPageCache *cache, uint32_t va, uint32_t *value)
{
    return xmv_read_bytes(cache, va, value, sizeof(*value));
}

/* Emulate the exact x86 helper at 00365d95. Its ECX points to the bit-reader
 * state, EDX to a VLC table. EAX returns the selected 12-bit code. The
 * function preserves EBX/ESI/EDI/ECX, updates the three-word state, and RETs.
 *
 * All observed callsites overwrite arithmetic flags before testing them, so
 * the original flags need not be synthesized here. On any failed guest-memory
 * access, leave the frame untouched and let FEX execute the original code. */
static bool xmv_vlc_fastpath(const HleCpu *c, NcFrame *f)
{
    if (c->eip != KOTOR_XMV_VLC_ENTRY || g_hle.title.xbe.title_id != 0x4c410003u ||
        g_xmv_vlc_verified_title_fp != g_hle.title.fp || !g_xmv_vlc_site_verified) {
        return false;
    }

    XmvPageCache page_cache = {0};
    const uint32_t state_va = c->regs[R_ECX];
    uint32_t return_pc = 0;
    XmvBitReader state;
    /* Keep the state update within one guest page so a failed write cannot
     * partially cross into an unmapped page. The return target must be XBE
     * code before we emulate RET. */
    if ((state_va & (HLE_PAGE_SIZE - 1u)) > HLE_PAGE_SIZE - sizeof(state) ||
        !xmv_read_bytes(&page_cache, state_va, &state, sizeof(state)) ||
        !xmv_read_bytes(&page_cache, c->regs[R_ESP], &return_pc, sizeof(return_pc)) ||
        !return_pc || !in_code(return_pc)) {
        return false;
    }

    uint32_t table = c->regs[R_EDX];
    uint32_t bit_buffer = state.bit_buffer;
    uint32_t bits_left = state.bits_left;
    uint32_t cursor = state.cursor;
    uint32_t result = 0;
    uint16_t root_entry = 0;
    bool found = false;

    if (!xmv_read_u16(&page_cache, table, &root_entry)) {
        return false;
    }

    /* A valid VLC table terminates quickly. The cap makes malformed tables
     * fall back to the original decoder rather than trapping the guest in C. */
    for (unsigned depth = 0; depth < 256; depth++) {
        const uint32_t root_bits = root_entry & 0x0fu;

        if ((int32_t)bits_left <= 0) {
            if (!xmv_read_u32(&page_cache, cursor, &bit_buffer)) {
                return false;
            }
            cursor += 4;
            bits_left += 32;
        }

        const uint8_t bl = (uint8_t)bits_left;
        const int32_t signed_bl = bl < 0x80u ? (int32_t)bl : (int32_t)bl - 0x100;
        uint32_t value;
        if (signed_bl < (int32_t)root_bits) {
            uint16_t following = 0;
            if (!xmv_read_u16(&page_cache, cursor + 2, &following)) {
                return false;
            }
            value = (bit_buffer << 16) | following;
            const uint8_t shift = (uint8_t)(0u - root_bits + (uint32_t)bl + 16u);
            value >>= shift & 31u;
        } else {
            const uint8_t shift = (uint8_t)(0u - root_bits + (uint32_t)bl);
            value = bit_buffer >> (shift & 31u);
        }

        const uint32_t mask = root_bits ? ((1u << root_bits) - 1u) : UINT32_MAX;
        const uint32_t index = value & mask;
        table += (index + 1u) << 1;

        uint16_t entry = 0;
        if (!xmv_read_u16(&page_cache, table, &entry)) {
            return false;
        }
        result = (uint32_t)entry >> 4;
        const uint32_t symbol_bits = entry & 0x0fu;
        if (symbol_bits) {
            bits_left -= symbol_bits;
            found = true;
            break;
        }

        /* A zero low nibble selects a deeper table. The fetched word is also
         * the next iteration's root entry, so keep it instead of reloading. */
        table += result << 1;
        if (!xmv_read_u16(&page_cache, table, &root_entry)) {
            return false;
        }
        bits_left -= (uint32_t)root_entry >> 4;
    }

    if (!found) {
        return false;
    }

    if ((int32_t)bits_left <= 0) {
        if (!xmv_read_u32(&page_cache, cursor, &bit_buffer)) {
            return false;
        }
        cursor += 4;
        bits_left += 32;
    }

    state.bit_buffer = bit_buffer;
    state.bits_left = bits_left;
    state.cursor = cursor;
    if (hle_va_rw(state_va, &state, sizeof(state), true)) {
        return false;
    }

    nc_frame_set_gpr(f, R_EAX, result);
    nc_frame_set_gpr(f, R_EDX, bit_buffer);
    nc_frame_set_gpr(f, R_ESP, c->regs[R_ESP] + 4u);
    nc_frame_set_eip(f, return_pc);

    static bool logged;
    if (!logged) {
        logged = true;
        hle_log("hakuX-hle-xmv", "native VLC page-cache fastpath active (LA-003 00365d95)");
    }
    return true;
}
#else
static bool xmv_vlc_fastpath_site(uint32_t va)
{
    (void)va;
    return false;
}

static bool xmv_frame_fastpath_site(uint32_t va)
{
    (void)va;
    return false;
}
#endif

static bool xmv_trace_enabled(void)
{
#ifdef __ANDROID__
    static unsigned polls;
    static bool enabled;
    if ((polls++ & 63u) == 0) {
        char v[PROP_VALUE_MAX] = "";
        hle_prop_get("debug.hakux.xmvtrace", v);
        enabled = !strcmp(v, "0") ? false : v[0] != 0;
    }
    return enabled;
#else
    return false;
#endif
}

static bool xmv_trace_site(uint32_t va)
{
    if (va != KOTOR_XMV_SOURCE_CALL && va != KOTOR_XMV_SOURCE_RET) {
        return false;
    }
    if (g_hle.title.xbe.title_id != 0x4c410003u || !xmv_trace_enabled()) {
        return false;
    }
    /* Refuse to hook a different LA-003 revision at these hard-coded VAs. */
    static const uint8_t call_bytes[] = {0xFF, 0x56, 0x1C}; /* call [esi+0x1c] */
    static const uint8_t ret_bytes[] = {0x3B, 0xC3};       /* cmp eax, ebx */
    uint8_t actual[sizeof(call_bytes)];
    const uint8_t *expected = va == KOTOR_XMV_SOURCE_CALL ? call_bytes : ret_bytes;
    const size_t n = va == KOTOR_XMV_SOURCE_CALL ? sizeof(call_bytes) : sizeof(ret_bytes);
    return !hle_va_rw(va, actual, n, false) && !memcmp(actual, expected, n);
}

static uint64_t xmv_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static XmvTrace *xmv_trace_slot(uint32_t tid, bool create)
{
    XmvTrace *free_slot = NULL;
    for (unsigned i = 0; i < sizeof(g_xmv_trace) / sizeof(g_xmv_trace[0]); i++) {
        if (g_xmv_trace[i].used && g_xmv_trace[i].tid == tid) {
            return &g_xmv_trace[i];
        }
        if (!g_xmv_trace[i].used && !free_slot) {
            free_slot = &g_xmv_trace[i];
        }
    }
    if (create && free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        free_slot->used = true;
        free_slot->tid = tid;
        return free_slot;
    }
    return NULL;
}

static void xmv_trace_hit(const HleCpu *c)
{
    const uint32_t va = c->eip;
    XmvTrace *s = xmv_trace_slot(c->thread_id, va == KOTOR_XMV_SOURCE_CALL);
    if (!s) {
        return;
    }
    if (va == KOTOR_XMV_SOURCE_CALL) {
        if (s->active) {
            s->nested_entries++;
        }
        s->active = true;
        s->start_ns = xmv_now_ns();
        s->callback = 0;
        s->context = 0;
        (void)hle_va_rw(c->regs[R_ESI] + 0x1c, &s->callback, sizeof(s->callback), false);
        (void)hle_va_rw(c->regs[R_ESI] + 0x24, &s->context, sizeof(s->context), false);
        if (s->calls < 8) {
            uint32_t ctx[8] = {0};
            const bool have_ctx = s->context && !hle_va_rw(s->context, ctx, sizeof(ctx), false);
            hle_log("hakuX-hle-xmv", "source-enter tid=%u call~%llu esi=%08x callback=%08x ctx=%08x ebp=%08x edi=%08x%s",
                    s->tid, (unsigned long long)(s->calls + 1), c->regs[R_ESI], s->callback,
                    s->context, c->regs[R_EBP], c->regs[R_EDI], have_ctx ? " ctx_words_present" : "");
            if (have_ctx) {
                hle_log("hakuX-hle-xmv", "source-ctx %08x: %08x %08x %08x %08x %08x %08x %08x %08x",
                        s->context, ctx[0], ctx[1], ctx[2], ctx[3], ctx[4], ctx[5], ctx[6], ctx[7]);
            }
        }
        return;
    }
    if (va != KOTOR_XMV_SOURCE_RET || !s->active) {
        return;
    }

    const uint64_t now = xmv_now_ns();
    const uint64_t elapsed = now >= s->start_ns ? now - s->start_ns : 0;
    /* At this callsite, [ebp-4] is the returned buffer pointer and
     * [ebp-0x1c] is the number of bytes available (confirmed by the
     * caller's subsequent null check and stream-offset increment). */
    uint32_t out_buffer = 0, out_bytes = 0;
    if (c->regs[R_EBP] >= 0x1c) {
        (void)hle_va_rw(c->regs[R_EBP] - 4, &out_buffer, sizeof(out_buffer), false);
        (void)hle_va_rw(c->regs[R_EBP] - 0x1c, &out_bytes, sizeof(out_bytes), false);
    }
    const uint32_t status = c->regs[R_EAX];
    s->active = false;
    s->calls++;
    s->total_ns += elapsed;
    if (elapsed > s->max_ns) {
        s->max_ns = elapsed;
    }
    s->total_bytes += out_bytes;
    s->empty_returns += out_buffer == 0 || out_bytes == 0;
    s->error_returns += (int32_t)status < 0;
    s->last_status = status;
    s->last_bytes = out_bytes;
    s->last_buffer = out_buffer;

    static unsigned preview_count;
    if (out_buffer && out_bytes >= 32 && preview_count < 12) {
        uint8_t preview[32];
        if (!hle_va_rw(out_buffer, preview, sizeof(preview), false)) {
            char hex[32 * 3 + 1];
            size_t used = 0;
            for (unsigned i = 0; i < sizeof(preview); i++) {
                used += (size_t)snprintf(hex + used, sizeof(hex) - used, "%02x%s",
                                         preview[i], i + 1 == sizeof(preview) ? "" : " ");
            }
            hle_log("hakuX-hle-xmv", "source-data tid=%u call=%llu ptr=%08x bytes=%u prefix=%s",
                    s->tid, (unsigned long long)s->calls, out_buffer, out_bytes, hex);
            preview_count++;
        }
    }

    if (s->calls <= 24) {
        hle_log("hakuX-hle-xmv",
                "source tid=%u call=%llu us=%llu status=%08x out_bytes=%u out_ptr=%08x callback=%08x ctx=%08x",
                s->tid, (unsigned long long)s->calls, (unsigned long long)(elapsed / 1000),
                status, out_bytes, out_buffer, s->callback, s->context);
    } else if ((s->calls & 63u) == 0) {
        hle_log("hakuX-hle-xmv",
                "summary tid=%u calls=%llu avg_us=%.1f max_us=%llu bytes=%llu empty=%llu errors=%llu nested=%llu "
                "last_status=%08x last_bytes=%u last_ptr=%08x",
                s->tid, (unsigned long long)s->calls,
                (double)s->total_ns / (double)s->calls / 1000.0,
                (unsigned long long)(s->max_ns / 1000),
                (unsigned long long)s->total_bytes,
                (unsigned long long)s->empty_returns,
                (unsigned long long)s->error_returns,
                (unsigned long long)s->nested_entries,
                s->last_status, s->last_bytes, s->last_buffer);
    }
}

/* Whether va is in an executable section of the title's XBE. */
static bool in_code(uint32_t va)
{
    const HleXbeInfo *x = &g_hle.title.xbe;
    for (unsigned i = 0; i < x->nsections; i++) {
        if ((x->sections[i].flags & 4) && va - x->sections[i].va < x->sections[i].vsize) {
            return true;
        }
    }
    return false;
}

/* debug (HAKUX_HLE_PROBE_STACK=1): the words of the stack that look like
 * return addresses: in the XBE's code, right after a call (E8 rel32, or
 * FF /2 with a register, a [reg+disp8] or a [disp32/reg+disp32] operand). */
static void backtrace(uint32_t esp, uint32_t va)
{
    static uint32_t st[512];
    unsigned words = 512;
    while (words >= 16 && hle_va_rw(esp, st, words * 4, false)) {
        words /= 2;                     /* the stack's top page is nearer */
    }
    char line[400] = "";
    int o = 0;
    unsigned n = 0;
    for (unsigned i = 0; i < words && n < 24 && o < (int)sizeof(line) - 12; i++) {
        const uint32_t r = st[i];
        uint8_t b[7];
        if (!in_code(r) || hle_va_rw(r - 7, b, sizeof(b), false)) {
            continue;
        }
        const bool call = b[2] == 0xE8 || (b[5] == 0xFF && (b[6] & 0x38) == 0x10 && (b[6] >> 6) == 3) ||
                          (b[4] == 0xFF && (b[5] & 0x38) == 0x10 && (b[5] >> 6) == 1) ||
                          (b[1] == 0xFF && (b[2] & 0x38) == 0x10 && ((b[2] >> 6) == 2 || (b[2] & 0xC7) == 5));
        if (call) {
            o += snprintf(line + o, sizeof(line) - (size_t)o, " +%x:%x", i * 4, r);
            n++;
        }
    }
    hle_log("hakuX-hle-probe", "%08x stack:%s", va, line);
}

bool hle_probe_at(uint32_t va)
{
    if (xmv_trace_site(va) || xmv_vlc_fastpath_site(va) || xmv_frame_fastpath_site(va)) {
        return true;
    }
    for (unsigned i = 0; i < MAX_PROBES && g_probe[i].va; i++) {
        if (g_probe[i].va == va) {
            return true;
        }
    }
    return false;
}

bool hle_probe_xmv_vlc_fastpath(const HleCpu *c, NcFrame *f)
{
#ifdef __ANDROID__
    return xmv_vlc_fastpath(c, f);
#else
    (void)c;
    (void)f;
    return false;
#endif
}

bool hle_probe_xmv_frame_fastpath(const HleCpu *c, NcFrame *f)
{
#ifdef __ANDROID__
    return xmv_frame_fastpath(c, f);
#else
    (void)c;
    (void)f;
    return false;
#endif
}

void hle_probe_hit(const HleCpu *c)
{
    const uint32_t va = c->eip;
    if (xmv_trace_site(va)) {
        xmv_trace_hit(c);
    }
    static int stack = -1;
    static uint32_t word_va;
    if (stack < 0) {
        const char *e = getenv("HAKUX_HLE_PROBE_STACK");
        stack = e && atoi(e) > 0;
        /* debug: HAKUX_HLE_PROBE_WORD=<va> (hex), that guest word with each hit */
        e = getenv("HAKUX_HLE_PROBE_WORD");
        word_va = e ? (uint32_t)strtoul(e, NULL, 16) : 0;
    }
#ifdef __ANDROID__
    /* debug.hakux.probe, a new value: each probe logs its first hits again
     * (a scene reached after the boot spent them) */
    static HleProp prop;
    static unsigned polls;
    char v[PROP_VALUE_MAX];
    if ((polls++ & 1023) == 0 && hle_prop_new(&prop, "debug.hakux.probe", v)) {
        for (unsigned i = 0; i < MAX_PROBES; i++) {
            g_probe[i].hits = 0;
        }
        hle_log("hakuX-hle-probe", "re-armed (%s)", v);
    }
#endif
    for (unsigned i = 0; i < MAX_PROBES; i++) {
        if (g_probe[i].va != va) {
            continue;
        }
        uint64_t n = ++g_probe[i].hits;
        if (n <= g_probe[i].first || n % 1000 == 0) {
            uint32_t st[8] = { 0 };
            hle_va_rw(c->regs[R_ESP], st, sizeof(st), false);
            hle_log("hakuX-hle-probe", "%08x #%llu eax %08x ecx %08x edx %08x ebx %08x esi %08x "
                    "edi %08x ebp %08x | esp %08x: %08x %08x %08x %08x %08x %08x %08x %08x",
                    va, (unsigned long long)n, c->regs[R_EAX], c->regs[R_ECX],
                    c->regs[R_EDX], c->regs[R_EBX], c->regs[R_ESI], c->regs[R_EDI],
                    c->regs[R_EBP], c->regs[R_ESP], st[0], st[1], st[2], st[3], st[4], st[5],
                    st[6], st[7]);
            if (stack) {
                backtrace(c->regs[R_ESP], va);
            }
            uint32_t w = 0;
            if (word_va && !hle_va_rw(word_va, &w, 4, false)) {
                hle_log("hakuX-hle-probe", "%08x #%llu word %08x = %08x", va, (unsigned long long)n,
                        word_va, w);
            }
        }
        break;
    }
}

/* Debug: HAKUX_HLE_PROBE_CODE="va:length,..." dumps guest XBE code bytes
 * once after the title is loaded. Kept opt-in: this is for identifying the
 * frame-level XMV decode boundary before installing a native decoder. */
static void probe_dump_code_regions(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    const char *p = getenv("HAKUX_HLE_PROBE_CODE");
#ifdef __ANDROID__
    /* The Android app cannot conveniently pass a process environment
     * variable, so expose the same one-shot XBE code dump through a property.
     * Set before launching the title, e.g.
     * debug.hakux.xmvcode=00361d00,00361f00,... */
    char property[PROP_VALUE_MAX] = "";
    if (!p || !p[0]) {
        hle_prop_get("debug.hakux.xmvcode", property);
        p = property;
    }
#endif
    if (p && p[0]) {
        hle_log("hakuX-hle-code", "dumping requested XBE regions: %s", p);
    }
    unsigned regions = 0;
    while (p && *p && regions < 8) {
        char *end = NULL;
        const uint32_t va = (uint32_t)strtoul(p, &end, 16);
        if (end == p) {
            break;
        }
        uint32_t len = 96;
        if (*end == ':') {
            len = (uint32_t)strtoul(end + 1, &end, 10);
        }
        if (*end && *end != ',') {
            break;
        }
        len = len > 128 ? 128 : len;
        if (va && len) {
            uint8_t bytes[128];
            if (!hle_va_rw(va, bytes, len, false)) {
                for (uint32_t off = 0; off < len; off += 16) {
                    char line[64];
                    size_t used = 0;
                    const uint32_t n = MIN(16u, len - off);
                    for (uint32_t i = 0; i < n && used + 4 < sizeof(line); i++) {
                        used += (size_t)snprintf(line + used, sizeof(line) - used, "%02x%s",
                                                 bytes[off + i], i + 1 == n ? "" : " ");
                    }
                    hle_log("hakuX-hle-code", "%08x: %s", va + off, line);
                }
            } else {
                hle_log("hakuX-hle-code", "%08x: unreadable (%u bytes)", va, len);
            }
            regions++;
        }
        p = *end == ',' ? end + 1 : end;
    }
}

unsigned hle_probe_register(void)
{
    probe_dump_code_regions();
    const char *e = getenv("HAKUX_HLE_PROBE");
    unsigned n = 0;
    memset(g_probe, 0, sizeof(g_probe));
    for (const char *p = e; p && *p && n < MAX_PROBES;) {
        char *end;
        uint32_t va = (uint32_t)strtoul(p, &end, 16);
        uint32_t first = 16;
        if (*end == ':') {
            first = (uint32_t)strtoul(end + 1, &end, 10);
        }
        if (va && !hle_probe_at(va)) {
            g_probe[n].va = va;
            g_probe[n].first = first;
            n++;
            hle_log("hakuX-hle-probe", "probe at %08x (first %u logged)", va, first);
        }
        p = *end == ',' ? end + 1 : end + strlen(end);
    }
    return n;
}
