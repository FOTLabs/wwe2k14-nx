// WWE's runtime character material baker runs while WM30 previews and matches
// load. Its final callback (83417E20) locks rendered RGBA8 levels, untiles them,
// and uses XGCopySurface (82CFD8F0) to compress them into the character's DXT1
// texture. This was initially misidentified as a movie frame copy.
//
// Failed allocations in the game's ranged physical heaps can leave a texture
// with no storage. The game does not check the locked pointer before reading it;
// the untile then faults at guest 00200000. Keep the null guards as crash
// protection. Separately, Renut must read back GPU-written pixels on LockRect
// (d3d/hooks/resource.cpp); skipping a copy cannot populate a manager's diffuse.
#include <atomic>
#include <cstdint>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>
#include <rex/system/xmemory.h>

REXCVAR_DECLARE(bool, wwe2k14_asset_trace);

REXCVAR_DEFINE_BOOL(wwe2k14_untile_null_guard, true, "WWE2K14",
                    "Skip the character texture copy (sub_82CF9F40 / sub_82CFD8F0 from sub_83417E20) when the texture or "
                    "buffer has no memory (its allocation failed), instead of copying from guest address 0");

REX_EXTERN(__imp__sub_82CF9F40);
REX_EXTERN(__imp__sub_82CFD8F0);

namespace {

constexpr uint32_t kCharacterCopyBegin = 0x83417E20, kCharacterCopyEnd = 0x834182A0;
std::atomic<uint32_t> g_skipped{0};

void NoteSkip(const char* which, uint32_t dst, uint32_t src, uint32_t lr) {
  const uint32_t n = g_skipped.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 16 || (n & (n - 1)) == 0) {
    REXLOG_WARN("[untile] {} skipped: destination {:08X}, source {:08X} (a texture without memory: its region is "
                "full), caller {:08X}; {} skipped so far",
                which, dst, src, lr, n);
  }
}

}  // namespace

REX_HOOK_RAW(sub_82CF9F40) {
  if (REXCVAR_GET(wwe2k14_untile_null_guard) && (!ctx.r3.u32 || !ctx.r6.u32)) {
    NoteSkip("untile", ctx.r3.u32, ctx.r6.u32, uint32_t(ctx.lr));
    return;
  }
  __imp__sub_82CF9F40(ctx, base);
}

REX_HOOK_RAW(sub_82CFD8F0) {
  const uint32_t lr = uint32_t(ctx.lr);
  if (REXCVAR_GET(wwe2k14_untile_null_guard) && lr >= kCharacterCopyBegin && lr < kCharacterCopyEnd &&
      (!ctx.r3.u32 || !ctx.r9.u32)) {
    NoteSkip("tile", ctx.r3.u32, ctx.r9.u32, lr);
    return;
  }
  const bool trace = REXCVAR_GET(wwe2k14_asset_trace) && lr >= kCharacterCopyBegin && lr < kCharacterCopyEnd;
  const uint32_t dst = ctx.r3.u32, src = ctx.r9.u32;
  if (trace && src && ctx.r10.u32 && ctx.r6.u32 && uint64_t(ctx.r10.u32) * ctx.r6.u32 <= (32u << 20)) {
    const auto* bytes = REX_KERNEL_MEMORY()->TranslateVirtual<const uint8_t*>(src);
    const uint32_t n = ctx.r10.u32 * ctx.r6.u32;
    uint32_t nonzero = 0;
    for (uint32_t i = 0; i < n; ++i) nonzero += bytes[i] != 0;
    REXLOG_INFO("[asset] final conversion source {:08X} bytes {} nonzero {}", src, n, nonzero);
  }
  if (trace)
    REXLOG_INFO("[asset] final texture conversion dst {:08X} pitch {} {}x{} format {:08X} src {:08X} pitch {} "
                "format {:08X} rect {:08X} flags {:X}", dst, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                ctx.r7.u32, src, ctx.r10.u32,
                rex::memory::load_and_swap<uint32_t>(REX_KERNEL_MEMORY()->TranslateVirtual<void*>(ctx.r1.u32 + 84)),
                rex::memory::load_and_swap<uint32_t>(REX_KERNEL_MEMORY()->TranslateVirtual<void*>(ctx.r1.u32 + 92)),
                rex::memory::load_and_swap<uint32_t>(REX_KERNEL_MEMORY()->TranslateVirtual<void*>(ctx.r1.u32 + 100)));
  __imp__sub_82CFD8F0(ctx, base);
  if (trace) {
    const auto* bytes = REX_KERNEL_MEMORY()->TranslateVirtual<const uint8_t*>(dst);
    uint32_t nonzero = 0;
    for (uint32_t i = 0; i < 4096; ++i) nonzero += bytes[i] != 0;
    REXLOG_INFO("[asset] final texture conversion result {:08X} dst {:08X} first 4096 nonzero {}", ctx.r3.u32, dst, nonzero);
  }
}
