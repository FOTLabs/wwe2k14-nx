/**
 * @file    gpu/render/draw.cpp
 */
#include "wwe2k14_renderer_stats.h"
#include "wwe2k14_stage_prof.h"  // wwe2k14 (2026-11-14): wwe2k14_spike_ms counters
#include "wwe2k14_skin_direct.h"  // wwe2k14 (2026-11-15, i-skin-direct)
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/draw_prof.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <cstdlib>
#include <vector>

#include <plume_render_interface.h>

#include <fmt/format.h>
#include <xxhash.h>

#include <rex/system/xmemory.h>

#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/backend/gpu_profile.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/render/format.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/sa2_line_compare.h"
#include "renut_engine/gpu/guest/guest_records.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/render/pipeline.h"
#include "renut_engine/gpu/guest/resources.h"
#include "renut_engine/gpu/render/shader_library.h"  // banjo-nx: ShaderBoolSpecMask
#include "renut_engine/gpu/render/surfaces.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/render/vertex_format.h"
#include "renut_engine/gpu/backend/video_internal.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>  // banjo-nx (2026-10-17): Deko3DBindMemExport
#endif
#include "renut_engine/gpu/banjo_renut_record.h"  // banjo-nx (package 28b)
#include <rex/cvar.h>

// banjo-nx (2026-10-17, a diagnostic for the deko3d renderer's missing river water): draws that read memexport results
// as vertices take them through the CPU path (wait for the export, read it back) instead of stream_convert_cs.
REXCVAR_DEFINE_BOOL(banjo_renut_diag_no_stream_convert, false, "Banjo/Renut",
                    "Diagnostic: exported streams reach their draws through the CPU (no stream_convert_cs)");
// banjo-nx (2026-10-17, a diagnostic for the depth of field that banjo_gpu_blend_skip breaks): pixel shaders (their
// 16-digit hashes, comma separated) left out of the blend skip.
REXCVAR_DECLARE(int32_t, wwe2k14_bind_log);  // render/textures.cpp
// wwe2k14 (2026-11-09): off: entrances and the post-match screen (the 4x 1280x736 scene, the only multisampled
// colour resolves WWE 2K14 makes) came out black on the console through DrawResolveMS; the 2D engine's blit
// (resolveTextureRegion) renders them. Cause in the drawn path not found yet.
// wwe2k14 (2026-11-15, i-stream-cache): the vertex streams converted at every flush are guest buffers the game rewrites
// (console82: ~22-48 a frame hashed whole after their conversion, ~0 of them ever promoted, the entry count flat in
// gameplay). A stream whose bytes changed at kVolatileChanges conversions in a row is "volatile": TrackConvertedStream
// stops hashing it after its conversion, except every kVolatileProbe-th conversion (a probe that finds the bytes held
// puts it back on the normal path). Only the caching decision changes; every draw still binds a conversion made at
// the flush or a copy proven as before.
REXCVAR_DEFINE_BOOL(wwe2k14_stream_volatile, false, "WWE2K14",
                    "Vertex streams rewritten at 8 conversions in a row are not hashed after each conversion (only "
                    "every 16th, which can put them back on the cache path); the converted geometry is unchanged");
REXCVAR_DEFINE_BOOL(wwe2k14_draw_resolve_ms, false, "WWE2K14",
                    "Multisampled colour resolves drawn (DrawResolveMS) instead of blitted, deko3d (black on the "
                    "console: entrances, 2026-11-09)");
// wwe2k14 (2026-11-20): the frame capture (FrameCaptureTick / FrameCaptureDraw below).
REXCVAR_DEFINE_INT32(wwe2k14_frame_capture_s, 0, "WWE2K14",
                     "Diagnostics: this many seconds after the first draw, capture one whole frame to capture_<n>.bin/"
                     ".txt beside the executable (0 off; L+R+Minus also captures the next frame on the Switch)");
REXCVAR_DEFINE_INT32(wwe2k14_frame_capture_max, 4, "WWE2K14",
                     "Diagnostics: the most frame captures in a run (L+R+Minus presses past it are ignored)");
REXCVAR_DEFINE_INT32(wwe2k14_frame_capture_mem_mb, 192, "WWE2K14",
                     "Diagnostics: the frame capture's guest memory dump cap in MB (texture extents and vertex streams)");

REXCVAR_DEFINE_STRING(wwe2k14_const_dump_ps, "", "WWE2K14",
                      "Pixel shader hashes (hex, comma-separated): each distinct set of their draws' float constants "
                      "is logged once ([constfull], the non-zero VS and PS registers), up to 24 a shader: material "
                      "constants to compare across platforms (2026-11-06, the glossy fighters)");
REXCVAR_DEFINE_STRING(banjo_renut_diag_stream_dump_vs, "", "Banjo/Renut",
                      "Diagnostic: log the vertex streams of draws with this vertex shader (hex hash): guest and "
                      "converted words of the first vertices ([streamdump], first 16 binds)");
REXCVAR_DEFINE_INT32(banjo_renut_diag_draw_log_s, 0, "Banjo/Renut",
                     "Diagnostic: this many seconds after the first draw, log every draw of the next two frames "
                     "([drawlog]: shaders, counts, target, state; 0 = off)");
REXCVAR_DEFINE_STRING(banjo_renut_diag_blend_skip_exclude, "", "Banjo/Renut",
                      "Diagnostic: pixel shader hashes (hex, comma separated) banjo_gpu_blend_skip leaves alone");

// sa2-nx (2026-10-20): see DrawStateLocked.
REXCVAR_DEFINE_BOOL(sa2_renut_chain_reuse, true, "SA2/Renderer",
                    "Renut's renderer (with sa2_renut_snapshot_deltas): a draw of the delta chain takes the previous "
                    "draw's pipeline key when nothing the key is made from changed (the device's render state chunks, "
                    "the shaders, the declaration, the targets, the primitive) instead of making it again")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_chain_reuse_verify, false, "SA2/Renderer",
                    "Tests (sa2_renut_chain_reuse): the key is made anyway and compared with the one taken; a "
                    "difference is logged and the made one used")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(wwe2k14_draw_run, false, "WWE2K14",
                    "Reuse the previous draw's pipeline key when marked render-state chunks contain identical key "
                    "bytes; keeps all shader, geometry, target and pipeline invalidation checks")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// wwe2k14 (2026-11-15, render-thread CPU): see PushSharedConstants and the run lines in DrawStateLocked.
REXCVAR_DEFINE_BOOL(wwe2k14_run_fast, false, "WWE2K14",
                    "Renut's renderer on deko3d (pushed constants): the pushed shared constants' lines compared in one "
                    "branch-free pass with the compare keys latched (no static guard per line), and for a chain draw "
                    "continuing the previous one (its push the last, the same render state, targets and viewport, no "
                    "fetches, exports or points) the 7 lines it provably shares with that draw not compared. Same "
                    "pushes. Off: the per-line loop")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_run_fast_verify, 0, "WWE2K14",
                     "Tests (wwe2k14_run_fast): the first N run draws compare the lines they skip with what the GPU "
                     "holds; a difference logs a DIFFERENCE line and turns the run lines off for the run. 0: off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_run_fast_verify_every, 0, "WWE2K14",
                     "Tests (wwe2k14_run_fast): after the first wwe2k14_run_fast_verify run draws, every Kth is "
                     "checked the same way. 0: none after the first N")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// wwe2k14 (2026-11-15, render-thread CPU per run hit, i-run-early): see DrawStateLocked ("run early").
REXCVAR_DEFINE_BOOL(wwe2k14_run_early, false, "WWE2K14",
                    "Renut's renderer on deko3d (with wwe2k14_run_fast and sa2_renut_chain_reuse): a chain draw that "
                    "continues the previous one with the same shaders, declaration, render state, targets, texture "
                    "and viewport words (a run hit, decided at the top of the draw) takes that draw's targets, depth "
                    "and pixel-shader decisions, viewport and shared constants instead of deriving them again; the "
                    "texture headers, the geometry, streams, float constants and binds are still done per draw. Off: "
                    "every chain draw derives them")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_run_early_verify, 256, "WWE2K14",
                     "Tests (wwe2k14_run_early): the first N early hits take the full path instead and compare its "
                     "targets, pixel shader, texture mask, viewport and scissor, shared constants and pipeline key with "
                     "what the early path would have used; a difference logs [runearly] DIFFERENCE and turns the early "
                     "path off for the run. 0: none")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_run_early_verify_every, 4096, "WWE2K14",
                     "Tests (wwe2k14_run_early): after the first wwe2k14_run_early_verify early hits, every Kth is "
                     "checked the same way. 0: none after the first N")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// wwe2k14 (2026-11-15, render-thread CPU per run hit, i-run-emit): see DrawStateLocked ("run emit").
REXCVAR_DEFINE_BOOL(wwe2k14_run_emit, false, "WWE2K14",
                    "Renut's renderer on deko3d (with wwe2k14_run_early and wwe2k14_reuse_bytes): the early run hit "
                    "also takes a chain draw whose texture fetch constants, texture words, index buffer, streams or "
                    "strides changed (and whose target, 0x29C0 and predication words did not): its textures are filled "
                    "again instead of dropping the early path; and an early draw whose host bind state is provably the "
                    "previous draw's (same list, no clear or resolve since, the same framebuffer, pipeline and uniform "
                    "buffers, targets in their write layouts) records only its deltas: the targets, layout, pipeline "
                    "and uniform binds and the pipeline key's tests are not made again. Off: every early draw binds "
                    "as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_run_emit_verify, 256, "WWE2K14",
                     "Tests (wwe2k14_run_emit): the first N emitted draws (and widened early hits) take the full path "
                     "instead and compare the host state (pipeline key and pipeline, framebuffer, layout, uniform "
                     "bindings, target layouts, epochs; targets, viewport and shared constants for widened hits); a "
                     "difference logs [runemit] DIFFERENCE and turns the emitter off for the run. 0: none")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_run_emit_verify_every, 4096, "WWE2K14",
                     "Tests (wwe2k14_run_emit): after the first wwe2k14_run_emit_verify, every Kth is checked the same "
                     "way. 0: none after the first N")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// wwe2k14 (2026-11-15, wwe2k14_draw_merge; i-draw-merge.md): see DrawStateLocked ("draw merge").
REXCVAR_DEFINE_BOOL(wwe2k14_draw_merge, false, "WWE2K14",
                    "Renut's renderer on deko3d (with wwe2k14_run_emit): a chain draw that only changes float constants "
                    "(no other device chunk changed, the same draw call, shaders and declaration as the previous chain "
                    "draw) takes the previous draw's geometry and vertex streams instead of preparing and binding them "
                    "again (tier b: separate host draws, only the constant updates between them; exact by construction). "
                    "Also counts the runs of such draws for the 10 s line. Off: every draw prepares its geometry and "
                    "streams")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_draw_merge_verify, 64, "WWE2K14",
                     "Tests (wwe2k14_draw_merge): the first N runs of constants-only draws (and every "
                     "wwe2k14_draw_merge_verify_every-th after) take nothing from the previous draw: the geometry and "
                     "streams are prepared and bound in full and compared with what would have been taken; a difference "
                     "logs [merge] DIFFERENCE and turns the merge off for the run. 0: none")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_draw_merge_verify_every, 1024, "WWE2K14",
                     "Tests (wwe2k14_draw_merge): after the first wwe2k14_draw_merge_verify runs, every Kth run is "
                     "checked the same way. 0: none after the first N")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_draw_merge_max, 64, "WWE2K14",
                     "wwe2k14_draw_merge: the most draws one merged run takes in a row; the next one starts a new run "
                     "(prepares in full). 0 or less: no cap")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_draw_merge_ab, 0, "WWE2K14",
                     "wwe2k14_draw_merge A/B: frames per phase, the merge on in even phases and off in odd ones, with the "
                     "render thread's time in the draws of each phase on the 10 s line. 0: off (merge always on)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// wwe2k14 (2026-11-11): see DrawStateLocked (the reuse of the previous chain draw's targets, texture words and viewport)
// and FillTextures (the header-by-base map).
REXCVAR_DEFINE_BOOL(wwe2k14_reuse_bytes, false, "WWE2K14",
                    "Renut's renderer (sa2_renut_chain_reuse): when a 64-byte device chunk the reuse of the previous "
                    "chain draw's targets, texture words or viewport tests changed, the device words they read are "
                    "compared with the previous draw's (the five target words; the 26 texture words; the predication "
                    "and 0x29C0) instead of missing: the index buffer and streams share the targets' chunk, the "
                    "strides the textures', the shaders the predication's. A texture reuse only the word test found "
                    "also writes the header-by-base map as the FillTextures it replaces would. Off: the chunk tests")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(wwe2k14_reuse_stats, false, "WWE2K14",
                    "Diagnostics (sa2_renut_chain_reuse): the chain draws' hits and misses of each reuse of the "
                    "previous draw (targets, texture words, viewport, pipeline key, pipeline) with the 10 s \"[renut] "
                    "device snapshots\" line. Off: not counted")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(wwe2k14_header_by_base_memo, false, "WWE2K14",
                    "Renut's renderer (WWE's fetch by base page): the header-by-base map is written only when the value "
                    "for that page changes, which a 256-entry mirror of the last writes tells without the map's lookup. "
                    "Off: written at every bound texture slot")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(wwe2k14_fetch_alloc_skip, false, "WWE2K14",
                    "Renut's renderer on deko3d, with sa2_renut_fetch_data_unread: a draw whose shaders fetch nothing "
                    "by address (fetch mask 0) makes no fetch data allocation in the upload ring (its address was "
                    "thrown away and nothing was copied into it). Off: a 16-byte allocation a draw, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_inline_line_compare, true, "SA2/Renderer",
                    "Renut's renderer on deko3d: the pushed shared constants' 64-byte lines are compared with what the "
                    "GPU holds by inline loads instead of a memcmp call per line (21 a draw). Off: memcmp")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_stream_mask, true, "SA2/Renderer",
                    "Renut's renderer: a draw's vertex streams are walked by the layout's mask of used streams instead "
                    "of a check of all 16")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_texture_defaults_copy, true, "SA2/Renderer",
                    "Renut's renderer: a draw's default texture and sampler words are one copy of a block made once")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_fetch_slots_skip, true, "SA2/Renderer",
                    "Renut's renderer on deko3d: a draw without vertex fetches skips the compare of the shared "
                    "constants' fetch slots when the last push had none either (both zero)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_fetch_data_unread, true, "SA2/Renderer",
                    "Renut's renderer on deko3d: a draw whose shaders fetch nothing by address gets fetch data address "
                    "and size 0 (they never read them) instead of a new allocation's, and no fetch binding")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_shared_partial_clear, true, "SA2/Renderer",
                    "Renut's renderer: a draw's shared constants are zeroed from the booleans on (848 of 1,360 bytes); "
                    "the texture and sampler words before them are all written by FillTextures. Off: all zeroed")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_lean_diagnostics, true, "SA2/Renderer",
                    "Renut's renderer: the per-draw counts only the 10 s log lines read (the draw kinds, the fetch "
                    "alignment census) are kept only while those lines are logged (log_level info or lower), and the "
                    "draw and stream dumps' checks are made once instead of a call per draw")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_lazy_resolve_mips, true, "SA2/Renderer",
                    "Renut's renderer at a render scale above 1 (docked 1080p): a colour resolve leaves its "
                    "destination's host mip levels to be made when a draw first samples it (or before anything else "
                    "writes it), not at every resolve: the front buffer, which only the present reads (level 0, 1:1), "
                    "and copies nothing samples no longer make them each frame (a draw and, on deko3d, a copy-engine "
                    "copy with a full barrier each side, per resolve). The same levels where they are read. Off: at "
                    "every resolve")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_clear_repeat, true, "SA2/Renderer",
                    "Renut's renderer: a whole clear of a target that holds exactly that clear already (its last whole "
                    "clear had the same values, and nothing has drawn into it or replaced its image since) is not sent "
                    "to the GPU (SA2 clears its scene target whole twice at the start of each frame). The same pixels. "
                    "Off: every clear sent")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_direct_resolve_mips, true, "SA2/Renderer",
                    "Renut's renderer on deko3d at a render scale above 1 (docked 1080p): a resolve destination's host "
                    "mip levels are drawn straight into the texture's own levels (render/textures.cpp "
                    "UpdateResolveMipsDirectLocked) instead of into a scratch target copied into the level on the copy "
                    "engine, which plume fences with a full barrier on each side. The same texels. Off: the scratch "
                    "target and the copy")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_colour_handover, true, "SA2/Renderer",
                    "Renut's renderer: a resolve of a whole single-sampled colour target into a destination of its "
                    "size is not copied: the destination's content stays in the target's image (the present and the "
                    "draws that sample it read it there), and at the target's next whole clear the destinations take "
                    "that image and the target gets their previous one (render/draw.cpp, \"Colour hand-over\"). The "
                    "frame's two copies of the scene (the front buffer and its copy) and the 512x512 passes' copies "
                    "are swaps of images. A draw into the target before then, or a sample that needs the copy's own "
                    "texture, copies it as before. The same pixels. Off: every resolve copied")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// wwe2k14 (2026-11-20, the dark managers): console97's frame capture had every dark character (Elizabeth, Heenan and
// the others drawn without a wetness map of their own) sample its 1x1 wetness map (t14, 4_4_4_4, resolved whole from a
// 1x1 colour target at load) through a hand-over view, and the wetness read high: ps 374283EE scales the diffuse by
// 1 + (c246 - 1) * t14.x with c246 = (0.66, 0, 0, 1), so dark to black. The ones with a wetness map of their own (a
// 1024x512 resolve, copied) were right, and the PC's copies of the same 1x1 maps too. A copy that small costs nothing.
REXCVAR_DEFINE_INT32(wwe2k14_resolve_watch_lo, 0, "WWE2K14/Diagnostics",
                     "Log ([reswatch]) every resolve whose destination's base is at or above this guest address and "
                     "below wwe2k14_resolve_watch_hi (decimal). 0/0: off");
REXCVAR_DEFINE_INT32(wwe2k14_resolve_watch_hi, 0, "WWE2K14/Diagnostics", "See wwe2k14_resolve_watch_lo");
REXCVAR_DEFINE_INT32(wwe2k14_handover_min_texels, 4096, "WWE2K14",
                     "Colour hand-over (sa2_renut_colour_handover) only for destinations of at least this many texels; "
                     "smaller resolves are copied. 0: any size (as before 2026-11-20)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DECLARE(bool, sa2_renut_neon_compare);  // sa2-nx (2026-10-20): backend/queued.cpp

namespace renut::gpu {

ChainHint g_chain_hint;
REXCVAR_DEFINE_BOOL(wwe2k14_draw_prof, false, "WWE2K14",
                    "Diagnostics: a draw's CPU time by step ([drawprof] with the 10 s report; render/draw_prof.h)");
namespace drawprof {
bool g_on = false;
uint64_t g_ticks[kSteps] = {}, g_last = 0, g_draws = 0;
uint32_t g_step = kOutside;
void Report() {
  static bool latched = false;
  if (!latched) {
    latched = true;
    g_on = REXCVAR_GET(wwe2k14_draw_prof);
    g_last = Tick();
    return;
  }
  if (!g_on || !g_draws)
    return;
  static const char *const kNames[kSteps] = {"outside", "capture", "apply", "shaders", "const prep", "targets",
                                             "textures", "viewport", "geometry", "fetch+const", "pipeline", "bind",
                                             "streams+draw", "after", "vertex fills", "texture fills",
                                             "kick", "present"};
#if defined(__aarch64__)
  uint64_t hz;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
  const double ns = 1e9 / double(hz);
#else
  const double ns = 1.0 / 3.6;  // PC: roughly, for the proportions only
#endif
  std::string line;
  double in_draw = 0;
  for (uint32_t i = 1; i < kSteps; ++i)
    in_draw += double(g_ticks[i]);
  for (uint32_t i = 1; i < kSteps; ++i)
    line += fmt::format("{}{} {:.2f}", i > 1 ? ", " : "", kNames[i], double(g_ticks[i]) * ns / 1000.0 / double(g_draws));
  RGPU_INFO("[drawprof] {} draws, {:.2f} us a draw in all; us a draw: {}", g_draws,
            in_draw * ns / 1000.0 / double(g_draws), line);
  for (uint64_t &t : g_ticks)
    t = 0;
  g_draws = 0;
}
}  // namespace drawprof  // sa2-nx (2026-10-20): draw.h

namespace {

// sa2-nx (2026-10-20, sa2_renut_lean_diagnostics): whether the per-draw diagnostic counts are kept (their lines are
// logged), once.
bool DiagCountsOn() {
  static const bool on = [] {
    if (!REXCVAR_GET(sa2_renut_lean_diagnostics))
      return true;
    auto *logger = ::rex::GetLoggerRaw(::rex::log::core());
    return logger && logger->should_log(spdlog::level::info);
  }();
  return on;
}

// sa2-nx (2026-10-28): sa2_renut_lazy_resolve_mips, once.
bool LazyResolveMipsOn() {
  static const bool on = REXCVAR_GET(sa2_renut_lazy_resolve_mips);
  return on;
}
// sa2-nx (2026-10-28): sa2_renut_colour_handover, once.
bool ColourHandOverOn() {
  static const bool on = REXCVAR_GET(sa2_renut_colour_handover);
  return on;
}
// sa2-nx (2026-10-28): sa2_renut_clear_repeat, once, and its count (render thread), logged every 3,000.
bool ClearRepeatOn() {
  static const bool on = REXCVAR_GET(sa2_renut_clear_repeat);
  return on;
}
void CountRepeatedClear() {
  static uint64_t count = 0;
  if (++count % 3000 == 1)
    RGPU_INFO("[renut] clears of a target that held that clear already, not sent: {} (sa2_renut_clear_repeat)", count);
}

// banjo_renut_diag_blend_skip_exclude: the pixel shader's hash is in the list (read once).
bool BlendSkipExcluded(const void *pixel_shader) {
  static const std::unordered_set<uint64_t> excluded = [] {
    std::unordered_set<uint64_t> set;
    const std::string list = REXCVAR_GET(banjo_renut_diag_blend_skip_exclude);
    size_t at = 0;
    while (at < list.size()) {
      const size_t comma = list.find(',', at);
      const std::string item = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
      if (!item.empty())
        set.insert(std::strtoull(item.c_str(), nullptr, 16));
      if (comma == std::string::npos)
        break;
      at = comma + 1;
    }
    return set;
  }();
  const auto *entry = static_cast<const ShaderCacheEntry *>(pixel_shader);
  return entry && !excluded.empty() && excluded.count(entry->hash);
}

constexpr u32 kMaxDrawVertices = 1u << 21;
constexpr u32 kMaxDrawIndices = 1u << 22;
constexpr u32 kMaxFetchCopyBytes = 32u << 20;
constexpr u32 kUpEndian = 2;  // Begin*Vertices fetch constants use 8in32

// Xenos primitive types (D3DPRIMITIVETYPE).
enum Primitive : u32 {
  kPointList = 1,
  kLineList = 2,
  kLineStrip = 3,
  kTriangleList = 4,
  kTriangleFan = 5,
  kTriangleStrip = 6,
  kRectangleList = 8,
  kLineLoop = 12,
  kQuadList = 13,
  kTrianglePatch = 17,  // tessellated draws only
  kQuadPatch = 18,
};

// SharedConstants as shader_common.h lays it out for RENUT_RECOMP (both the
// SPIR-V raw loads and the DXIL cbuffer packoffsets).
struct SharedConstants {
  u32 texture_indices[3][32];  // 0: [2D, 3D, cube][fetch constant]
  u32 sampler_indices[32];     // 384
  u32 booleans[8];             // 512: VS bools 0-127, PS bools 128-255
  // 544 / 568: screen-space draws (screen_space): what the Xenos viewport
  // transform left of scale and offset, per axis, in pixels (see
  // ComputeViewport).
  float screen_offset[2];      // 544
  float alpha_threshold;       // 552
  u32 alpha_test_func;         // 556: CompareFunction, 7 (always) when disabled
  uint64_t vertex_fetch_data;  // 560: device address of this draw's fetch copies (SPIR-V)
  float screen_scale[2];       // 568
  u32 vertex_fetch_slots[96];  // 576: per fetch index, copy offset | endian
  uint64_t memexport_address;  // 960: device address of the export buffer (SPIR-V)
  // 968: 1 when the vertex shader's positions are in pixels (the viewport
  // transform off) and it maps them to clip space itself; 0 when the host
  // viewport does it.
  u32 screen_space;
  // 972, banjo-nx (package 27; was padding): the byte size of the fetch data from vertex_fetch_data, the bound of
  // vfetchMemoryClamped (shader_common.h): the predicated-block pass runs bone fetches unconditionally in that form.
  u32 vertex_fetch_bytes;
  // 976: memexport windows: guest byte address, size, byte offset in the
  // export buffer. None yet, so memExport stores nothing.
  u32 memexport_streams[4][4];
  // 1040: tessellated draws: patch kind (0 none, 1 triangles, 2 quads),
  // segments per edge, first patch index; other draws: [3] what the host vertex
  // ID lacks of the guest vertex index (renutVertexRegisters).
  u32 tessellation[4];
  // 1056: per vertex input the shader reads with vfetchBound, its element as the
  // bound declaration describes it: stream fetch index, offset and stride in
  // dwords, D3DDECLTYPE (see DescribeBoundFetches).
  u32 bound_fetch[16][4];
  // 1312: point sprites (point_sprite_gs.hlsl): the render state's point width
  // and height, minimum and maximum size, in pixels (PA_SU_POINT_SIZE holds
  // half the size in 12.4 fixed point, PA_SU_POINT_MINMAX the size).
  float point_state[4];
  // 1328: the size in guest pixels of what clip space spans (the host
  // viewport, which is 'resolution_scale' times that), and padding.
  float viewport_size[2];
  float resolution_scale;  // 1336: of the render targets (ResolutionScale)
  // 1340, banjo-nx: FLT_MAX, the Xenos clamps' bound the SPIR-V shaders read here (shader_common.h; was padding).
  float flt_max;
  // 1344 (Renut upstream 574b488, Beta-Nut 4: "fixed an issue where jinjo bingo would show a black square instead of
  // the silhouette"; banjo-nx 2026-10-19): in guest pixels, what the pixel position is relative to: a draw predicated
  // to one tile has the tile's corner (ViewportState::pixel_origin).
  float pixel_origin[2];
  float pad_1352[2];
};
static_assert(offsetof(SharedConstants, sampler_indices) == 384);
static_assert(offsetof(SharedConstants, booleans) == 512);
static_assert(offsetof(SharedConstants, screen_offset) == 544);
static_assert(offsetof(SharedConstants, screen_scale) == 568);
static_assert(offsetof(SharedConstants, screen_space) == 968);
static_assert(offsetof(SharedConstants, alpha_test_func) == 556);
static_assert(offsetof(SharedConstants, vertex_fetch_data) == 560);
static_assert(offsetof(SharedConstants, vertex_fetch_slots) == 576);
static_assert(offsetof(SharedConstants, memexport_address) == 960);
static_assert(offsetof(SharedConstants, memexport_streams) == 976);
static_assert(offsetof(SharedConstants, tessellation) == 1040);
static_assert(offsetof(SharedConstants, bound_fetch) == 1056);
static_assert(offsetof(SharedConstants, point_state) == 1312);
static_assert(offsetof(SharedConstants, viewport_size) == 1328);
static_assert(offsetof(SharedConstants, resolution_scale) == 1336);
static_assert(offsetof(SharedConstants, pixel_origin) == 1344);
static_assert(sizeof(SharedConstants) == 1360);
static_assert(sizeof(SharedConstants) == kSharedConstantsUboBytes);

// The guest D3DDevice a draw reads its state from: the live device, or a
// recorded copy of its first kDeviceSnapshotSize bytes.
class GuestDevice {
public:
  explicit GuestDevice(const u8 *bytes) : bytes_(bytes) {}
  bool valid() const { return bytes_ != nullptr; }
  const d3d::Device &dev() const { return *reinterpret_cast<const d3d::Device *>(bytes_); }
  u32 U32(u32 offset) const { return *reinterpret_cast<const be_u32 *>(bytes_ + offset); }
  u8 U8(u32 offset) const { return bytes_[offset]; }
  float F32(u32 offset) const {
    const u32 bits = U32(offset);
    float value;
    std::memcpy(&value, &bits, 4);
    return value;
  }
  // Xenos fetch constant 'index' (0-95) word 0/1 as a vertex fetch constant.
  u32 VertexFetchWord(u32 index, u32 word) const {
    return U32(u32(offsetof(d3d::Device, m_Constants)) + index * 8 + word * 4);
  }

private:
  const u8 *bytes_;
};

// A shader stage's last float constant upload: the guest bytes of the registers
// it holds, reused while the next draw's shader reads only registers it holds
// with the same bytes.
struct ConstantUpload {
  UploadAllocation alloc;
  u32 valid[8] = {};  // registers written to alloc, bit i = register i
  u8 bytes[256 * 16];  // their guest (big-endian) bytes
  // The replay (ReplayConstants::replay) whose draw last made 'valid' match
  // its constants, since when that replay's dirty groups are the only ones
  // that can differ; 0 for none.
  uint64_t replay = 0;
  // banjo-nx (banjo_gpu_literals_cbuf): the shader whose literal registers alloc holds (UploadFloatConstants).
  const ShaderCacheEntry *literals = nullptr;
  // banjo-nx (2026-10-19, banjo_deko3d_push_constants): the registers of the pushed uniform buffer that hold
  // 'literals''s literal values (cleared where a group update overwrites one).
  u32 literal_regs[8] = {};
};

// State bound on the current command list, reset whenever a new one begins.
struct Bound {
  uint64_t generation = UINT64_MAX;
  const plume::RenderFramebuffer *framebuffer = nullptr;
  const plume::RenderPipeline *pipeline = nullptr;
  bool layout = false;
  UploadAllocation zero_stream;
  ConstantUpload vs_constants, ps_constants;
  // banjo-nx (2026-10-19, banjo_deko3d_push_constants): the models of the pushed uniform buffers, apart from the ring
  // uploads' (point-sprite draws keep those, and the two must not share one model: emulator verify run 60).
  ConstantUpload pushed_vs, pushed_ps;
  bool blend_constant_set = false;
  float blend_constant[4] = {};

  // State as the draws last set it on the list, which most draws in a row
  // share (the viewport, the zero stream, the memexport buffer): setting it
  // again cost a driver call each. Both backends keep all of it across
  // pipeline and framebuffer changes; D3D12 root descriptors are dropped with
  // the root signature, so they go with 'layout'.
  bool viewport_set = false;
  plume::RenderViewport viewport;
  plume::RenderRect scissor;
  uint32_t viewport_count = 0;  // viewports and scissors set (SetViewport)
  bool root_set[kDrawRootMemExport + 1] = {};
  plume::RenderBufferReference roots[kDrawRootMemExport + 1];
  struct Stream {
    bool set = false;
    plume::RenderVertexBufferView view;
    plume::RenderInputSlot slot;
  };
  Stream streams[kZeroStreamSlot + 1];
  bool index_set = false;
  plume::RenderIndexBufferView index;
  // banjo-nx (banjo_renut_shared_dedupe): the last SharedConstants upload and its bytes, which a draw with the same
  // bytes reuses (no upload, and set 7 stays bound).
  UploadAllocation shared_alloc;
  bool shared_valid = false;
  SharedConstants shared_bytes;
  // banjo-nx (2026-10-19, banjo_deko3d_push_constants): what the pushed shared uniform buffer holds (valid once the
  // list's first pushed draw sent it whole), and whether plume reads bound textures from it.
  bool pushed_shared_valid = false;
  bool shared_words_set = false;
  SharedConstants pushed_shared;
  // banjo-nx: the uniform buffer sets 5-7 last bound (Vulkan), and their offsets.
  const plume::RenderDescriptorSet *constant_sets[3] = {};
  uint32_t constant_offsets[3] = {};
};
Bound g_bound;

// banjo-nx: binds a constant upload's uniform buffer set at its offset (Vulkan), unless it is bound there already:
// most draws in a row reuse the vertex shader's constants, and many the pixel shader's.
void BindConstantSet(plume::RenderCommandList *cmd, uint32_t set_index, plume::RenderDescriptorSet *set,
                     uint64_t offset) {
  const uint32_t slot = set_index - kVertexConstantsSet;
  const uint32_t offset32 = uint32_t(offset);
  if (g_bound.constant_sets[slot] == set && g_bound.constant_offsets[slot] == offset32)
    return;
  cmd->setGraphicsDescriptorSetDynamic(set, set_index, &offset32, 1);
  g_bound.constant_sets[slot] = set;
  g_bound.constant_offsets[slot] = offset32;
}

// The last declaration a draw looked up by VA (otherwise a registry lookup
// under its lock per draw): draws in a row mostly use the same one. Cleared
// when a declaration goes (ForgetVertexDeclarationLocked).
u32 g_last_declaration_va = 0;
VertexDeclarationRecord *g_last_declaration = nullptr;

bool SameReference(const plume::RenderBufferReference &a, const plume::RenderBufferReference &b) {
  return a.ref == b.ref && a.offset == b.offset;
}

// wwe2k14 (2026-11-06, glossy fighters): the viewports and scissors of the last draws (runs of the same one counted),
// logged at each resolve into a cube ([cuberes]), to compare the cube face renders across platforms.
struct VpRec {
  plume::RenderViewport v;
  plume::RenderRect r;
  uint32_t n;
};
static VpRec g_vp_ring[16];
static uint32_t g_vp_head = 0;
static void RecordViewport(const plume::RenderViewport &v, const plume::RenderRect &r) {
  VpRec &last = g_vp_ring[(g_vp_head + 15) % 16];
  if (g_vp_head && last.v.x == v.x && last.v.y == v.y && last.v.width == v.width && last.v.height == v.height &&
      last.r.left == r.left && last.r.top == r.top && last.r.right == r.right && last.r.bottom == r.bottom) {
    ++last.n;
    return;
  }
  g_vp_ring[g_vp_head++ % 16] = {v, r, 1};
}
static std::string TakeViewportLog() {
  std::string out;
  const uint32_t n = std::min<uint32_t>(g_vp_head, 16);
  for (uint32_t i = g_vp_head - n; i < g_vp_head; ++i) {
    const VpRec &e = g_vp_ring[i % 16];
    out += fmt::format("[{}x vp {},{} {}x{} z{}-{} sc {},{}-{},{}] ", e.n, e.v.x, e.v.y, e.v.width, e.v.height,
                       e.v.minDepth, e.v.maxDepth, e.r.left, e.r.top, e.r.right, e.r.bottom);
  }
  g_vp_head = 0;
  return out;
}

// plume's Vulkan pipelines have one viewport and scissor per color target
// (all dynamic), each of which a draw must have set; they all get the same.
void SetViewport(plume::RenderCommandList *cmd, const plume::RenderViewport &viewport,
                 const plume::RenderRect &scissor, uint32_t color_count) {
  RecordViewport(viewport, scissor);
  // Every index set so far is rewritten, so none keeps an older value.
  uint32_t count = std::clamp(color_count, 1u, uint32_t(d3d::kMaxRenderTargets));
  if (g_bound.viewport_set)
    count = std::max(count, g_bound.viewport_count);
  const plume::RenderViewport &v = g_bound.viewport;
  const plume::RenderRect &r = g_bound.scissor;
  const bool more = count > g_bound.viewport_count;
  if (!g_bound.viewport_set || more || v.x != viewport.x || v.y != viewport.y ||
      v.width != viewport.width || v.height != viewport.height ||
      v.minDepth != viewport.minDepth || v.maxDepth != viewport.maxDepth) {
    const plume::RenderViewport viewports[d3d::kMaxRenderTargets] = {viewport, viewport, viewport,
                                                                     viewport};
    cmd->setViewports(viewports, count);
    g_bound.viewport = viewport;
  }
  if (!g_bound.viewport_set || more || r.left != scissor.left || r.top != scissor.top ||
      r.right != scissor.right || r.bottom != scissor.bottom) {
    const plume::RenderRect scissors[d3d::kMaxRenderTargets] = {scissor, scissor, scissor, scissor};
    cmd->setScissors(scissors, count);
    g_bound.scissor = scissor;
  }
  if (!g_bound.viewport_set || more)
    g_bound.viewport_count = count;
  g_bound.viewport_set = true;
}

void SetRootDescriptor(plume::RenderCommandList *cmd, const plume::RenderBufferReference &ref,
                       uint32_t index) {
  if (g_bound.root_set[index] && SameReference(g_bound.roots[index], ref))
    return;
  cmd->setGraphicsRootDescriptor(ref, index);
  g_bound.roots[index] = ref;
  g_bound.root_set[index] = true;
}

// wwe2k14 (2026-11-15, wwe2k14_draw_merge): vertex buffer binds recorded so far (the merge's verify and hold read it).
uint64_t g_vb_binds = 0;

void SetVertexBuffer(plume::RenderCommandList *cmd, const plume::RenderVertexBufferView &view,
                     const plume::RenderInputSlot &slot) {
  Bound::Stream &b = g_bound.streams[slot.index];
  if (b.set && SameReference(b.view.buffer, view.buffer) && b.view.size == view.size &&
      b.slot.stride == slot.stride && b.slot.classification == slot.classification)
    return;
  ++g_vb_binds;
  cmd->setVertexBuffers(slot.index, &view, 1, &slot);
  b.set = true;
  b.view = view;
  b.slot = slot;
}

void SetIndexBuffer(plume::RenderCommandList *cmd, const plume::RenderIndexBufferView &view) {
  const plume::RenderIndexBufferView &b = g_bound.index;
  if (g_bound.index_set && SameReference(b.buffer, view.buffer) && b.size == view.size &&
      b.format == view.format)
    return;
  cmd->setIndexBuffer(&view);
  g_bound.index = view;
  g_bound.index_set = true;
}

// The blend constant (RB_BLEND_RED..ALPHA) the draw's blend controls read, or
// false if none reads it. The host has a single constant for BLEND_FACTOR, so a
// colour factor that reads the constant alpha gets the alpha in rgb as well.
bool DrawBlendConstant(const d3d::Device &dev, const PipelineKey &key, float rgba[4]) {
  constexpr u32 kConstantColor = u32(D3DBlend::BlendFactor);
  constexpr u32 kOneMinusConstantAlpha = u32(D3DBlend::InvConstantAlpha);
  constexpr u32 kConstantAlpha = u32(D3DBlend::ConstantAlpha);
  bool used = false, color_reads_color = false, color_reads_alpha = false;
  for (u32 i = 0; i < key.color_count; ++i) {
    // RB_BLENDCONTROL factors: colour src 0, colour dst 8, alpha src 16, alpha dst 24.
    for (u32 shift : {0u, 8u, 16u, 24u}) {
      const u32 factor = (key.blend_control[i] >> shift) & 0x1F;
      if (factor < kConstantColor || factor > kOneMinusConstantAlpha)
        continue;
      used = true;
      if (shift < 16)
        (factor >= kConstantAlpha ? color_reads_alpha : color_reads_color) = true;
    }
  }
  if (!used)
    return false;
  const d3d::ValuesPacket &v = dev.m_ValuesPacket;
  const float alpha = v.BlendAlpha;
  const bool replicate_alpha = color_reads_alpha && !color_reads_color;
  if (color_reads_alpha && color_reads_color) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      RGPU_WARN("Blend control {:08X} reads both the constant colour and alpha; the host uses the colour",
                key.blend_control[0]);
    }
  }
  rgba[0] = replicate_alpha ? alpha : float(v.BlendRed);
  rgba[1] = replicate_alpha ? alpha : float(v.BlendGreen);
  rgba[2] = replicate_alpha ? alpha : float(v.BlendBlue);
  rgba[3] = alpha;
  return true;
}

std::vector<u32> g_indices;  // scratch for index reads

// SetTilesLocked / SetReplayPredicationLocked.
std::vector<ClearRect> g_tiles;
u32 g_replay_predication = ~0u;

// A vertex stream as a draw reads it: guest vertices through a host layout.
struct StreamKey {
  const u8 *guest;
  uint64_t layout_hash;
  u32 stream, stride, count, endian;
  bool operator==(const StreamKey &) const = default;
};
struct StreamKeyHash {
  size_t operator()(const StreamKey &k) const {
    uint64_t h = uint64_t(reinterpret_cast<uintptr_t>(k.guest)) * 0x9E3779B97F4A7C15ull;
    h ^= k.layout_hash + 0x632BE59BD9B4E019ull + (h << 6) + (h >> 2);
    h ^= (uint64_t(k.stream) << 48 | uint64_t(k.endian) << 40 | k.stride) + (h << 6) + (h >> 2);
    h ^= uint64_t(k.count) * 0xFF51AFD7ED558CCDull + (h << 6) + (h >> 2);
    return size_t(h);
  }
};

// Vertex data a draw reads from guest buffers, read when the ring is kicked
// off (FlushVertexFillsLocked) rather than at the draw call: the GPU starts on
// a draw only after the kick, and the game may still write the buffers the
// draw uses until then.
struct PendingStreamFill {
  HostVertexStream stream;
  const u8 *guest = nullptr;
  u32 stride = 0, count = 0, endian = 0;
  u8 *host = nullptr;
  StreamKey key{};   // cacheable: the g_stream_cache entry
  bool cacheable = false;
  bool dynamic = false;  // wwe2k14 (i-stream-cache): not cacheable because its entry is marked dynamic (else no entry)
};
struct PendingCopy {
  const u8 *src = nullptr;
  u8 *dst = nullptr;
  u32 size = 0;
};
std::vector<PendingStreamFill> g_stream_fills;
std::vector<PendingCopy> g_copy_fills;

// Fetch data copies (UploadVertexFetchData) queued since the last flush, by
// guest bytes: they all read memory at the flush, so a later draw that reads
// the same bytes takes the queued copy rather than another. Where in its
// upload chunk the copy is (the draw's fetch slots count from the chunk's
// start). A generation, bumped at each flush, retires them all at once.
struct FetchCopy {
  const u8 *src = nullptr;
  u32 size = 0;
  uint64_t generation = 0;
  const plume::RenderBuffer *buffer = nullptr;
  u32 offset = 0;
};
constexpr u32 kFetchCopyBits = 8;
FetchCopy g_fetch_copies[1u << kFetchCopyBits];
uint64_t g_fetch_copy_generation = 1;

FetchCopy &FetchCopyFor(const u8 *src, u32 size) {
  const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(src)) ^ (uint64_t(size) << 40);
  return g_fetch_copies[(key * 0x9E3779B97F4A7C15ull) >> (64 - kFetchCopyBits)];
}

// Streams queued in g_stream_fills since the last flush. The fills all read
// guest memory at the flush, so a later draw that reads the same guest
// vertices through the same host layout draws from the upload already queued.
// banjo-nx (2026-10-19, render-thread proposal 20): an open-addressed table with a generation (no node allocated per
// stream and freed at each flush); a stream that finds no free slot within kQueuedProbe is converted again (as without
// the table: only slower).
struct QueuedStream {
  StreamKey key{};
  UploadAllocation alloc;
  uint64_t generation = 0;
};
constexpr uint32_t kQueuedStreamSlots = 2048;  // a power of two
constexpr uint32_t kQueuedProbe = 16;
std::vector<QueuedStream> g_queued_streams(kQueuedStreamSlots);
uint64_t g_queued_generation = 1;

const UploadAllocation *FindQueuedStream(const StreamKey &key) {
  const size_t h = StreamKeyHash{}(key);
  for (uint32_t i = 0; i < kQueuedProbe; ++i) {
    const QueuedStream &q = g_queued_streams[(h + i) & (kQueuedStreamSlots - 1)];
    if (q.generation != g_queued_generation)
      return nullptr;
    if (q.key == key)
      return &q.alloc;
  }
  return nullptr;
}

void AddQueuedStream(const StreamKey &key, const UploadAllocation &alloc) {
  const size_t h = StreamKeyHash{}(key);
  for (uint32_t i = 0; i < kQueuedProbe; ++i) {
    QueuedStream &q = g_queued_streams[(h + i) & (kQueuedStreamSlots - 1)];
    if (q.generation != g_queued_generation || q.key == key) {
      q.key = key;
      q.alloc = alloc;
      q.generation = g_queued_generation;
      return;
    }
  }
}

// Converted streams (and index ranges, below) kept across frames. Most are
// geometry the game never rewrites, which every draw would otherwise convert
// again. A stream whose guest bytes hash the same at kStableFlushes flushes in
// a row gets a persistent converted copy, which draws bind while the bytes
// still hash the same, checked off the render thread once every
// kCacheVerifyFrames frames a draw reads it: hashing every copy every frame
// cost more than any other part of a draw. A stream the game rewrites
// kMaxCacheDrops times is never cached again. A copy no draw has read for
// kStreamCacheIdleFrames goes: turning back to a scene within that converts
// nothing again.
constexpr u32 kStableFlushes = 3;
constexpr uint64_t kCacheVerifyFrames = 4;
constexpr u32 kMaxCacheDrops = 3;
constexpr uint64_t kStreamCacheIdleFrames = 3600;
constexpr uint64_t kStreamCacheMaxBytes = 768ull << 20;
uint64_t g_stream_cache_bytes = 0;
uint64_t g_stream_cache_frame = 0;
// banjo-nx (2026-10-17): FlushVertexFillsLocked's calls (every kick, and the end of every command list): the points
// after which the game may learn the GPU is done with what the draws before read, and write those buffers again.
// banjo_renut_exact_streams proves a cached copy once per interval between two of them.
uint64_t g_flush_serial = 0;
// banjo-nx (package 28, banjo_renut_diag_resolve_trace): draws since the last change of targets.
uint32_t g_trace_draws = 0;

// A cached copy's memory: part of one of the pool's buffers.
struct PoolSpan {
  plume::RenderBuffer *buffer = nullptr;
  u8 *cpu = nullptr;
  u32 chunk = 0;
  uint64_t offset = 0;
  u32 size = 0;
  explicit operator bool() const { return buffer != nullptr; }
  plume::RenderBufferReference Ref() const { return plume::RenderBufferReference(buffer, offset); }
};

// Where the cached copies live: a few large upload buffers, mapped once, that
// copies are carved from. A buffer of its own per copy cost a driver
// allocation each, and a scene coming into view made hundreds of copies in a
// frame. A freed span is reused once the frame slot it was freed in has
// finished on the GPU (DrainSlot), as retired resources are. A chunk left
// with nothing in it is released (the first one stays): the copies of a
// scene the game has left go after kStreamCacheIdleFrames, and their memory
// with them.
class CopyPool {
public:
  PoolSpan Allocate(u32 size) {
    const uint64_t need = (uint64_t(size) + kAlign - 1) & ~(kAlign - 1);
    for (u32 i = 0; i < chunks_.size(); ++i) {
      if (PoolSpan span = Take(i, need); span)
        return span;
    }
    const u32 index = AddChunk(need);
    if (index == UINT32_MAX)
      return {};
    return Take(index, need);
  }

  void Free(const PoolSpan &span) {
    if (span)
      deferred_[State().frame].push_back(span);
  }

  // The slot's lists have finished: what was freed while it recorded is free.
  void ReleaseSlot(uint32_t slot) {
    for (const PoolSpan &span : deferred_[slot]) {
      Chunk &chunk = chunks_[span.chunk];
      Insert(chunk, span.offset, span.size);
      // Spans hold their chunk's index, so the entry stays for AddChunk to
      // reuse. The other slot may still draw from it: retired, not freed.
      if (span.chunk != 0 && chunk.free.size() == 1 && chunk.free.begin()->second == chunk.size) {
        Video::RetireLocked(std::move(chunk.buffer));
        chunk.cpu = nullptr;
        chunk.free.clear();
        chunk.size = 0;
      }
    }
    deferred_[slot].clear();
  }

  // Host memory the chunks hold.
  uint64_t Bytes() const {
    uint64_t bytes = 0;
    for (const Chunk &chunk : chunks_)
      bytes += chunk.size;
    return bytes;
  }

private:
  static constexpr uint64_t kChunkSize = 64ull << 20;
  static constexpr uint64_t kAlign = 256;

  struct Chunk {
    std::unique_ptr<plume::RenderBuffer> buffer;  // null once released
    u8 *cpu = nullptr;
    uint64_t size = 0;
    std::map<uint64_t, uint64_t> free;  // offset -> size, adjacent ranges merged
  };

  // The index of a new chunk of at least 'min_size' bytes, or UINT32_MAX.
  u32 AddChunk(uint64_t min_size) {
    const uint64_t size = std::max(kChunkSize, min_size);
    auto buffer = State().device->createBuffer(plume::RenderBufferDesc::UploadBuffer(
        size, plume::RenderBufferFlag::VERTEX | plume::RenderBufferFlag::INDEX));
    void *mapped = buffer ? buffer->map() : nullptr;
    if (!mapped)
      return UINT32_MAX;
    u32 index = 0;
    while (index < chunks_.size() && chunks_[index].buffer)
      ++index;
    if (index == chunks_.size())
      chunks_.emplace_back();
    buffer->setName("renut stream cache #" + std::to_string(index));
    Chunk &chunk = chunks_[index];
    chunk.buffer = std::move(buffer);
    chunk.cpu = static_cast<u8 *>(mapped);
    chunk.size = size;
    chunk.free.emplace(0, size);
    return index;
  }

  // First fit in chunk 'index'.
  PoolSpan Take(u32 index, uint64_t size) {
    Chunk &chunk = chunks_[index];
    for (auto it = chunk.free.begin(); it != chunk.free.end(); ++it) {
      if (it->second < size)
        continue;
      const uint64_t offset = it->first, left = it->second - size;
      chunk.free.erase(it);
      if (left)
        chunk.free.emplace(offset + size, left);
      PoolSpan span;
      span.buffer = chunk.buffer.get();
      span.cpu = chunk.cpu + offset;
      span.chunk = index;
      span.offset = offset;
      span.size = u32(size);
      return span;
    }
    return {};
  }

  static void Insert(Chunk &chunk, uint64_t offset, uint64_t size) {
    auto next = chunk.free.lower_bound(offset);
    if (next != chunk.free.begin()) {
      auto prev = std::prev(next);
      if (prev->first + prev->second == offset) {
        offset = prev->first;
        size += prev->second;
        chunk.free.erase(prev);
      }
    }
    if (next != chunk.free.end() && offset + size == next->first) {
      size += next->second;
      chunk.free.erase(next);
    }
    chunk.free.emplace(offset, size);
  }

  std::vector<Chunk> chunks_;
  std::vector<PoolSpan> deferred_[kFramesInFlight];
};
CopyPool g_copy_pool;

// A direct-mapped memo of a node map's entries by key hash, in front of the
// stream and index caches: draws look up the same keys every frame, and the
// map's bucket and node chain were cache misses each time (a tenth of the
// render thread). Here a repeat is one line and the entry itself, which the
// draw reads anyway. The entries stay where they are until erased (the map is
// node-based, a rehash moves none), so the memo is cleared whenever the map
// erases any.
template <typename Map, typename Hash, u32 kBits>
class EntryMemo {
public:
  using Entry = typename Map::value_type;

  // banjo-nx (2026-10-19, render-thread proposal 9): the slot holds the key itself, so a hit compares it in the slot's
  // line (no read of the node's key, a second cache miss: the node is read after for its fields only).
  Entry *Find(const typename Map::key_type &key, size_t hash) const {
    const Slot &slot = slots_[Index(hash)];
    return slot.entry && slot.hash == hash && slot.key == key ? slot.entry : nullptr;
  }

  // The map's entry for 'key', made if 'make' (else null when it has none).
  Entry *Get(Map &map, const typename Map::key_type &key, bool make) {
    const size_t hash = Hash{}(key);
    if (Entry *entry = Find(key, hash))
      return entry;
    auto it = map.find(key);
    if (it == map.end()) {
      if (!make)
        return nullptr;
      it = map.try_emplace(key).first;
    }
    slots_[Index(hash)] = {hash, &*it, key};
    return &*it;
  }

  void Clear() { std::fill(std::begin(slots_), std::end(slots_), Slot{}); }

private:
  struct Slot {
    size_t hash = 0;
    Entry *entry = nullptr;
    typename Map::key_type key{};
  };
  static u32 Index(size_t hash) {
    return u32((uint64_t(hash) * 0x9E3779B97F4A7C15ull) >> (64 - kBits));
  }
  Slot slots_[1u << kBits];
};

struct CachedStream {
  uint64_t hash = 0;  // guest bytes at the last conversion, or of the copy
  u32 stable = 0;     // flushes in a row that converted the same bytes
  u32 drops = 0;      // copies dropped because the guest bytes changed
  bool dynamic = false;
  PoolSpan copy;
  u32 bytes = 0;
  uint64_t last_used = 0;               // g_stream_cache_frame
  uint64_t checked_frame = UINT64_MAX;  // g_stream_cache_frame the copy was last checked in
  uint64_t proven_flush = UINT64_MAX;   // banjo-nx: g_flush_serial the copy was last hashed equal in
  uint64_t exact_frame = UINT64_MAX;    // banjo-nx: g_stream_cache_frame of its last exact check (repeat count)
  u32 converted = 0;  // wwe2k14 (i-stream-cache): conversions TrackConvertedStream saw (0: first sight)
  u32 changes = 0;    // wwe2k14 (wwe2k14_stream_volatile): conversions in a row whose bytes had changed
};
using StreamCache = std::unordered_map<StreamKey, CachedStream, StreamKeyHash>;
StreamCache g_stream_cache;
EntryMemo<StreamCache, StreamKeyHash, 12> g_stream_memo;  // banjo-nx: 4,096 slots of a key each (proposal 9)

// Whether a cached copy last checked in 'checked_frame' is due a check now.
bool CacheCheckDue(uint64_t checked_frame) {
  return checked_frame == UINT64_MAX || g_stream_cache_frame - checked_frame >= kCacheVerifyFrames;
}

// banjo-nx (package 27c): banjo_renut_exact_streams' checks, through a memo of the ranges hashed in this interval
// (between two kicks): a buffer cached under several stream keys (layouts, stream slots) or index keys is read once.
// Exact as the checks themselves: they hash at the first use in the interval, and so does the memo's first.
struct IntervalHash {
  const void *data = nullptr;
  size_t size = 0;
  uint64_t serial = UINT64_MAX;
  uint64_t hash = 0;
};
IntervalHash g_interval_hashes[4096];

// banjo-nx (2026-10-19, CPU proposal 1, banjo_renut_store_cards): the store cards (rex/system/xmemory.h,
// tools/store_cards.py). Every guest store outside the stack zeroes the card of its page (the byte at its guest page
// number in the first MB of the guest window), and so does every host writer of guest memory. A copy's check reads the
// cards of its pages, sets those it finds written back to 1 and records the interval (g_flush_serial) it found them in;
// the copy is current when no page of it was found written in or after the interval it was last proven in. A write
// whose card the check reads before its data is visible is found in that interval, so the copy is hashed again in the
// next one, when the data has long landed: the cards never answer for an interval in which they were cleared.
//
// A physical page's cards are those of the views the guest writes it through: 0xA0000000, 0xC0000000, 0xE0000000
// (4 KB lower: guest 0xE0000000 is physical 0x1000) and, in the first 16 MB, 0x7F000000. A store marks its first
// byte's page only, so an unaligned store that runs into the next page leaves that page's cards clean: a page also
// counts as written when the page before it was.
uint32_t g_page_serial[0x20000];

// banjo_renut_store_cards_verify (PC): what the checks found. [0] pages read, [1] found written, [2..5] by the view
// 0xA0000000 / 0xC0000000 / 0xE0000000 / 0x7F000000, [6] copies written only through the page before theirs,
// [7] copies hashed after a written page whose bytes had not changed, [8] copies not in physical memory.
uint64_t g_card_diag[9];
uint32_t g_card_samples[8];
uint32_t g_card_sample_count;

bool LogLimited(uint32_t &counter, uint32_t limit);

// The cards: the guest window's first MB (rex::memory::g_store_cards, a runtime variable this file cannot link to on
// Windows, where the runtime is a DLL).
u8 *StoreCards() {
  static u8 *const cards = REX_KERNEL_MEMORY()->virtual_membase();
  return cards;
}

// The physical address of the guest memory at 'data' (a pointer into the raw physical view, or into the guest window at
// a guest address of one of the views of physical memory: a vertex or index buffer's CPU address, where the game wrote
// it), or UINT32_MAX for anything else.
u32 PhysicalOf(const u8 *data) {
  static const u8 *const physical = GuestPhysicalPtr<const u8>(0);
  const uintptr_t raw = uintptr_t(data) - uintptr_t(physical);
  if (raw < 0x20000000u)
    return u32(raw);
  const uint64_t window = uint64_t(uintptr_t(data) - uintptr_t(StoreCards()));
  if (window >= 0x100000000ull)
    return UINT32_MAX;
  u32 va = u32(window);
  if (rex::memory::detail::PhysicalHostOffset(va) && va >= 0xE0001000u)
    va -= 0x1000u;  // the PC's host offset of the 0xE0000000 view
  if (va >= 0xA0000000u)
    return (va & 0x1FFFFFFFu) + (va >= 0xE0000000u ? 0x1000u : 0u);
  if (va >= 0x7F000000u && va < 0x80000000u)
    return va - 0x7F000000u;
  return UINT32_MAX;
}

bool PagesClean(const u8 *data, size_t bytes, uint64_t proven) {
  u8 *cards = StoreCards();
  const u32 offset = cards && bytes ? PhysicalOf(data) : UINT32_MAX;
  const bool diag = banjo::renut_gpu::StoreCardsVerifyOn();
  if (offset == UINT32_MAX || bytes > 0x20000000u - offset) {
    if (diag)
      ++g_card_diag[7 + 1];  // not physical memory
    return false;
  }
  const u32 serial = u32(g_flush_serial);
  const u32 last = u32((uint64_t(offset) + bytes - 1) >> 12);
  u32 page = offset >> 12;
  page -= page != 0;
  bool clean = true;
  const u32 own_first = offset >> 12;
  bool own_written = false;
  for (; page <= last; ++page) {
    u8 *a = cards + 0xA0000u + page, *c = cards + 0xC0000u + page;
    u8 *e = page ? cards + 0xE0000u + page - 1 : a, *f = page < 0x1000u ? cards + 0x7F000u + page : a;
    // wwe2k14 (2026-11-15, i-run-early task 2): 1 and 3 (wwe2k14_skin_direct.h kSkinCardSeen) are "no write since a
    // check"; 0 (a store, a host writer) and 2 (the native skinner) are written.
    const auto noted = [](u8 v) { return v == 1 || v == ::wwe2k14::skin_direct::kSkinCardSeen; };
    if (diag) {
      ++g_card_diag[0];
      const bool va = !noted(*a), vc = !noted(*c), ve = !noted(*e), vf = !noted(*f);
      if (va || vc || ve || vf) {
        ++g_card_diag[1];
        g_card_diag[2] += va;
        g_card_diag[3] += vc;
        g_card_diag[4] += ve;
        g_card_diag[5] += vf;
        own_written |= page >= own_first;
        if (g_card_sample_count < 8)
          g_card_samples[g_card_sample_count++] = page | (va ? 1u << 28 : 0) | (vc ? 1u << 29 : 0) |
                                                  (ve ? 1u << 30 : 0) | (vf ? 1u << 31 : 0);
      }
    }
    // wwe2k14 (2026-11-15, i-skin-direct): anything but 1 is written. Guest stores and host writers leave 0; the
    // native skinner leaves 2 (wwe2k14_skin_direct.h kSkinCard: its own proof that no other writer followed it).
    // wwe2k14 (2026-11-15, i-run-early task 2): a written card is noted as before (1), except the skinner's 2, which
    // becomes 3 (kSkinCardSeen) by compare-and-swap: Renut's caches read 3 as 1, and the skinner's copy keeps its proof
    // (it was refused at the flush whenever any check here had reset its pages' 2 to 1 first). The swap fails only when a
    // store's 0 landed since the load, which then stays (written again at the next check; no proof for the skinner). A
    // card already noted (1 or 3) is not written at all.
    const u8 card_a = __atomic_load_n(a, __ATOMIC_RELAXED), card_c = __atomic_load_n(c, __ATOMIC_RELAXED);
    const u8 card_e = __atomic_load_n(e, __ATOMIC_RELAXED), card_f = __atomic_load_n(f, __ATOMIC_RELAXED);
    if (!noted(card_a) || !noted(card_c) || !noted(card_e) || !noted(card_f)) {
      const auto note = [&noted](u8 *card, u8 seen) {
        if (seen == ::wwe2k14::skin_direct::kSkinCard) {
          u8 expected = ::wwe2k14::skin_direct::kSkinCard;
          __atomic_compare_exchange_n(card, &expected, ::wwe2k14::skin_direct::kSkinCardSeen, false, __ATOMIC_RELAXED,
                                      __ATOMIC_RELAXED);
        } else if (!noted(seen)) {
          __atomic_store_n(card, u8(1), __ATOMIC_RELAXED);
        }
      };
      note(a, card_a);
      note(c, card_c);
      note(e, card_e);
      note(f, card_f);
      g_page_serial[page] = serial;
    }
    if (g_page_serial[page] >= u32(proven))
      clean = false;
  }
  if (diag && !clean && !own_written && own_first != 0 && g_page_serial[own_first - 1] >= u32(proven))
    ++g_card_diag[6];
  return clean;
}

// The diagnostics' 10 s line (banjo_renut_tuning.cpp calls it in verify mode).
extern "C" uint64_t RexStoreCardsHostBytes(int which);

// Whether the cards prove a cached copy last proven in interval 'proven' (UINT64_MAX: never, made at a flush) whose
// guest bytes hashed 'hash' then. The cards are read, and cleared, before any hash of the range in this interval.
bool CardsProve(const u8 *data, size_t bytes, uint64_t proven, uint64_t hash) {
  if (!banjo::renut_gpu::StoreCardsOn())
    return false;
  const bool clean = PagesClean(data, bytes, proven) && proven != UINT64_MAX;
  if (clean && banjo::renut_gpu::StoreCardsVerifyOn() && banjo::renut_gpu::ContentHash64(data, bytes) != hash) {
    static uint32_t logged = 0;
    if (LogLimited(logged, 32)) {
      static const u8 *const physical = GuestPhysicalPtr<const u8>(0);
      RGPU_WARN("[cards] physical {:08X}-{:08X} ({} bytes) changed under clean cards: a writer of guest memory that "
                "marks none (banjo_renut_store_cards_verify)",
                u32(data - physical), u32(data - physical + bytes - 1), bytes);
    }
    banjo::renut_gpu::CountCardsMissed(bytes);
    return false;
  }
  banjo::renut_gpu::CountCards(bytes, clean);
  return clean;
}

uint64_t ExactHash(const void *data, size_t size) {
  const uintptr_t k = (reinterpret_cast<uintptr_t>(data) >> 4) ^ (uintptr_t(size) * 0x9E3779B1u);
  IntervalHash &e = g_interval_hashes[(k ^ (k >> 12)) & 4095];
  if (e.serial == g_flush_serial && e.data == data && e.size == size) {
    banjo::renut_gpu::CountExactMemoHit(size);
    return e.hash;
  }
  e = {data, size, g_flush_serial, banjo::renut_gpu::ContentHash64(data, size)};
  return e.hash;
}

uint64_t HashGuestStream(const StreamKey &key) {
  // banjo-nx: banjo_renut_pmull_hash (the PMULL CRC-64 on ARM).
  return banjo::renut_gpu::ContentHash64(key.guest, size_t(key.count) * key.stride);
}

// The cached copies' checks, hashed off the render thread: every copy's guest
// bytes each kCacheVerifyFrames frames was a twentieth of its time. A copy
// found stale is dropped when the render thread takes the results, at the next
// frame (AdvanceStreamCacheFrameLocked), so a rewritten range can draw from
// its old copy for about a frame longer than the check interval alone allows.
template <typename Key, uint64_t (*Hash)(const Key &)>
class ContentVerifier {
public:
  struct Check {
    Key key;
    uint64_t hash;  // the copy's hash when submitted
  };

  ~ContentVerifier() {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    wake_.notify_one();
    if (thread_.joinable())
      thread_.join();
  }

  // Render thread. Collected until the frame's Flush: waking the worker for
  // each check was a system call per draw.
  void Submit(const Key &key, uint64_t hash) { submitted_.push_back({key, hash}); }

  // Render thread, once a frame: hands the frame's checks to the worker.
  void Flush() {
    if (submitted_.empty())
      return;
    {
      std::lock_guard lock(mutex_);
      if (!thread_.joinable())
        thread_ = std::thread([this] { Run(); });
      pending_.insert(pending_.end(), submitted_.begin(), submitted_.end());
    }
    submitted_.clear();
    wake_.notify_one();
  }

  // Render thread: the checks whose bytes no longer hash as submitted.
  void TakeStale(std::vector<Check> &out) {
    std::lock_guard lock(mutex_);
    out.swap(stale_);
    stale_.clear();
  }

private:
  void Run() {
    // banjo-nx: the background core and priority on the Switch (banjo_renut_tuning.h).
    banjo::renut_gpu::OnBackgroundThreadStart("content verifier");
    std::vector<Check> batch;
    std::unique_lock lock(mutex_);
    for (;;) {
      wake_.wait(lock, [this] { return stop_ || !pending_.empty(); });
      if (stop_)
        return;
      batch.swap(pending_);
      lock.unlock();
      // Guest memory stays mapped; a read torn by a game write only fails
      // the check, which converts the range again.
      std::erase_if(batch, [](const Check &c) { return Hash(c.key) == c.hash; });
      lock.lock();
      stale_.insert(stale_.end(), batch.begin(), batch.end());
      batch.clear();
    }
  }

  std::vector<Check> submitted_;  // render thread only
  std::mutex mutex_;
  std::condition_variable wake_;
  std::vector<Check> pending_, stale_;
  bool stop_ = false;
  std::thread thread_;
};
ContentVerifier<StreamKey, HashGuestStream> g_stream_verifier;

void DropCachedCopy(CachedStream &c) {
  if (!c.copy)
    return;
  g_stream_cache_bytes -= c.bytes;
  g_copy_pool.Free(c.copy);
  c.copy = {};
  c.bytes = 0;
}

// After a flush converted 'f': count how long its bytes have held, and give a
// stream that has held long enough its persistent copy.
void TrackConvertedStream(const PendingStreamFill &f) {
  auto it = g_stream_cache.find(f.key);
  if (it == g_stream_cache.end())
    return;
  CachedStream &c = it->second;
  if (c.dynamic || c.copy)
    return;
  // wwe2k14 (2026-11-15, wwe2k14_stream_volatile): a stream rewritten at kVolatileChanges conversions in a row is
  // hashed again only at every kVolatileProbe-th conversion. Skipped, it keeps stable 0 (its last hash differed) and
  // no copy: the next draw converts it at the flush, as after a differing hash. A probe that finds the bytes held
  // zeroes changes, so from then on it is hashed every time and promoted as before.
  constexpr u32 kVolatileChanges = 8, kVolatileProbe = 16;
  static const bool volatile_skip = REXCVAR_GET(wwe2k14_stream_volatile);
  const u32 seen = c.converted++;
  if (volatile_skip && c.changes >= kVolatileChanges && seen % kVolatileProbe != 0) {
    banjo::renut_gpu::CountStreamConversion(banjo::renut_gpu::kConvVolatile, 0);
    return;
  }
  const uint64_t hash = HashGuestStream(f.key);
  ::wwe2k14::stageprof::SpikeCount(::wwe2k14::stageprof::kSpStreamHashed);  // wwe2k14 (2026-11-14): wwe2k14_spike_ms
  const bool same = seen != 0 && hash == c.hash;
  banjo::renut_gpu::CountStreamConversion(seen == 0 ? banjo::renut_gpu::kConvNew
                                          : same    ? banjo::renut_gpu::kConvUnpromoted
                                                    : banjo::renut_gpu::kConvChanged,
                                          uint64_t(f.count) * f.stride);
  c.changes = same ? 0 : c.changes + 1;
  c.stable = hash == c.hash ? c.stable + 1 : 0;
  c.hash = hash;
  const u32 bytes = f.count * f.stream.host_stride;
  if (c.stable + 1 < kStableFlushes ||
      g_stream_cache_bytes + bytes > banjo::renut_gpu::StreamCacheMaxBytes(kStreamCacheMaxBytes))  // banjo-nx
    return;
  const PoolSpan copy = g_copy_pool.Allocate(bytes);
  if (!copy)
    return;
  // Converted again rather than copied from f.host: upload memory is
  // write-combined, slow to read back.
  ConvertVertices(f.stream, f.guest, f.stride, f.count, f.endian, copy.cpu);
  c.copy = copy;
  c.bytes = bytes;
  ::wwe2k14::stageprof::SpikeCount(::wwe2k14::stageprof::kSpStreamNew);  // wwe2k14 (2026-11-14): wwe2k14_spike_ms
  c.checked_frame = g_stream_cache_frame;
  c.proven_flush = UINT64_MAX;  // banjo-nx: made at a flush; proven again at its first use after it
  g_stream_cache_bytes += bytes;
}

// wwe2k14 (2026-11-15, wwe2k14_run_emit): SyncBound's calls so far. Every draw, clear and resolve calls it once at its
// top, so a draw that finds it one past the previous chain draw's value knows no clear or resolve ran in between (the
// emitter's bind hold, DrawStateLocked).
uint64_t g_sync_serial = 0;

void SyncBound(VideoState &s) {
  ++g_sync_serial;
  if (g_bound.generation != s.list_generation) {
    g_bound = Bound{};
    g_bound.generation = s.list_generation;
  }
}

bool LogLimited(uint32_t &counter, uint32_t limit = 8) {
  return counter++ < limit;
}

// Guest VA or GPU physical address to a host pointer.
const u8 *AddressPtr(u32 address) {
  if (address < 0x20000000u)
    return GuestPhysicalPtr<const u8>(address);
  return GuestPtr<const u8>(address);
}

plume::RenderPrimitiveTopology Topology(u32 primitive) {
  switch (primitive) {
  case kPointList:
    return plume::RenderPrimitiveTopology::POINT_LIST;
  case kLineList:
    return plume::RenderPrimitiveTopology::LINE_LIST;
  case kLineStrip:
  case kLineLoop:
    return plume::RenderPrimitiveTopology::LINE_STRIP;
  case kTriangleStrip:
    return plume::RenderPrimitiveTopology::TRIANGLE_STRIP;
  default:  // lists, and fans / quads expanded to lists
    return plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  }
}

// ---------------------------------------------------------------------------
// Render targets
// ---------------------------------------------------------------------------

struct Targets {
  HostSurface *colors[d3d::kMaxRenderTargets] = {};
  uint32_t color_count = 0;
  HostSurface *depth = nullptr;
  // In guest pixels, as everything the draws and clears work out; host
  // viewports, scissors and rects are 'scale' times that (HostSurface::scale).
  uint32_t width = 0, height = 0;
  RenderScale scale;
  // The size the guest surface header gives; smaller than width x height for
  // a target grown for tiling (SetTilingExtentLocked).
  uint32_t guest_width = 0, guest_height = 0;
};

// banjo-nx (2026-10-19, banjo_deko3d_depth_handover; "Depth hand-over" below): the targets of the draw whose textures
// FillTextures binds (a destination is not sampled from the image of a target of its own draw), and what is done
// before a depth target is bound again.
const Targets *g_handover_targets = nullptr;
void DepthHandOverBeforeBindLocked(HostSurface *surface, const plume::RenderRect *clear_rect, u32 clear_flags);

// A rect in guest pixels as host pixels of targets 'scale' times the size.
plume::RenderRect ScaleRect(const plume::RenderRect &rect, RenderScale scale) {
  return plume::RenderRect(scale.Coord(rect.left), scale.Coord(rect.top), scale.Coord(rect.right),
                           scale.Coord(rect.bottom));
}

bool GatherTargets(const GuestDevice &device, Targets &t) {
  for (u32 i = 0; i < d3d::kMaxRenderTargets; ++i) {
    const u32 va = device.U32(d3d::kDeviceOffsetRenderTargets + i * 4);
    if (!va)
      break;
    HostSurface *surface = GetHostSurfaceLocked(va);
    if (!surface || surface->depth)
      break;
    t.colors[t.color_count++] = surface;
  }
  HostSurface *depth = GetHostSurfaceLocked(device.U32(d3d::kDeviceOffsetDepthStencil));
  if (depth && depth->depth)
    t.depth = depth;
  if (!t.color_count && !t.depth)
    return false;
  const HostSurface *first = t.color_count ? t.colors[0] : t.depth;
  t.width = first->width;
  t.height = first->height;
  t.scale = first->scale;
  // A pass over targets rendered at different scales (graphics_options) would
  // address them alike; the options pick only targets drawn on their own. The
  // post-processing buffers render at 1x with the scene's depth still bound,
  // untested (on the console too its pitch is not theirs), so only colors count.
  bool mixed = false;
  for (uint32_t i = 1; i < t.color_count; ++i)
    mixed = mixed || t.colors[i]->scale != t.scale;
  if (mixed) {
    static uint32_t logged = 0;
    if (LogLimited(logged, 8)) {
      RGPU_WARN("Draw binds color targets of different render scales ({}x{} at {:.3g}x)",
                first->width, first->height, t.scale.Factor());
    }
  }
  t.guest_width = d3d::SurfaceWidth(first->size_word);
  t.guest_height = d3d::SurfaceHeight(first->size_word);
  // sa2-nx (2026-10-20, diagnostic): a depth target smaller than the colour targets. The draw area and scissor follow
  // the first colour target; a pixel past the depth target's edge is undefined on D3D12 and a "ZT width violation"
  // GPU exception on Maxwell (the PC's GPU reset at 04:45 with it, from some process). Counted for the report.
  if (t.depth && t.color_count && (t.depth->width < t.width || t.depth->height < t.height)) {
    static uint32_t logged = 0;
    if (logged++ < 8)
      RGPU_WARN("Draw binds a depth target smaller than its colour target: colour {:08X} {}x{}, depth {:08X} {}x{}",
                t.colors[0]->guest_va, t.width, t.height, t.depth->guest_va, t.depth->width, t.depth->height);
  }
  return true;
}

// gpu_profile: draws into 't', by their host size and attachments.
uint32_t TargetsProfileLabel(const Targets &t) {
  HostSurface *first = t.color_count ? t.colors[0] : t.depth;
  const uint32_t variant = t.color_count ? (t.depth ? 1 : 0) : 2;
  uint32_t &label = first->profile_labels[variant];
  if (label == UINT32_MAX) {
    static const char *const kKinds[3] = {"color", "color+depth", "depth"};
    label = gpu_profile::Label(fmt::format("draws {}x{} {}", first->scale.Size(first->width),
                                           first->scale.Size(first->height), kKinds[variant]));
  }
  return label;
}

// banjo-nx (banjo_renut_diag_gpu_shaders, package 28b): the draw's pass split by its pixel shader and blending.
uint32_t ShaderProfileLabel(const Targets &t, const ShaderRecord *ps, const PipelineKey &key) {
  const uint32_t target = TargetsProfileLabel(t);
  // RB_BLENDCONTROL ONE / ZERO / ADD for colour and alpha (BlendDesc's no-blend case).
  const bool blended = key.color_count && (key.blend_control[0] & 0x1FFF1FFF) != 0x00010001;
  const uint64_t k = (uint64_t(target) << 44) ^ (ps ? ps->hash : 0x5A5A5A5Au) ^ (blended ? (1ull << 63) : 0);
  static std::unordered_map<uint64_t, uint32_t> labels;
  if (auto it = labels.find(k); it != labels.end())
    return it->second;
  const std::string name = ps ? fmt::format("{} | PS {:016X}{}", gpu_profile::Name(target), ps->hash,
                                            blended ? " blended" : "")
                              : fmt::format("{} | no pixel shader", gpu_profile::Name(target));
  const uint32_t label = gpu_profile::Label(name);
  labels.emplace(k, label);
  return label;
}

// wwe2k14 (2026-11-11, GPU time: the match frame's two full-screen copies made "after all"). In a match the scene is
// drawn straight into the 1280x720 target, resolved whole into the post-processing textures (colour AE190DE0, depth
// AE190F00: both handed over, no copy), and then, before anything overwrites it:
//  - the 320x180 blur passes are drawn with the scene's depth target still bound, though they neither test nor write
//    depth: the bind made the depth resolve after all (a drawn conversion, ~0.7 ms);
//  - the frame's depth-only clear bound the scene's colour target with it: the colour resolve was copied after all;
//    and the hand-over would not let the depth texture take the image at that clear, as the stencil is not cleared;
//  - the composite (a full-screen opaque draw into the scene's target, reading the resolved colour) would copy it too.
// Four settings, each off in the code:
//  wwe2k14_depth_unused       a draw with no depth test and no stencil is drawn without its depth target;
//  wwe2k14_clear_depth_only   a clear of depth or stencil only binds the depth target alone;
//  wwe2k14_depth_clear_take   a whole depth clear lets the resolved texture take the image though the stencil is
//                             not cleared (the target's new image has no stencil content: the next use of the
//                             stencil before a stencil clear is logged, [taken-stencil]);
//  wwe2k14_overwrite_take_ps  pixel shaders (hashes) whose draw overwrites its whole target, unblended: the resolved
//                             texture takes the image and the target gets another (the composites).
REXCVAR_DEFINE_BOOL(wwe2k14_depth_unused, false, "WWE2K14",
                    "A draw with no depth test and no stencil is drawn without its depth target (off: bound)");
REXCVAR_DEFINE_BOOL(wwe2k14_clear_depth_only, false, "WWE2K14",
                    "A clear of depth or stencil only binds the depth target alone (off: with the colour targets)");
REXCVAR_DEFINE_BOOL(wwe2k14_depth_clear_take, false, "WWE2K14",
                    "A whole depth clear lets a handed-over depth resolve take the image though the stencil is not "
                    "cleared (off: the resolve is drawn after all)");
REXCVAR_DEFINE_STRING(wwe2k14_overwrite_take_ps, "", "WWE2K14",
                      "Pixel shader hashes (hex, comma separated) whose unblended draw overwrites its whole target: "
                      "a handed-over colour resolve takes the image instead of being copied (empty: off)");
static bool DepthUnusedOn() {
  static const bool on = REXCVAR_GET(wwe2k14_depth_unused);
  return on;
}
static bool ClearDepthOnlyOn() {
  static const bool on = REXCVAR_GET(wwe2k14_clear_depth_only);
  return on;
}
static bool DepthClearTakeOn() {
  static const bool on = REXCVAR_GET(wwe2k14_depth_clear_take);
  return on;
}
static bool OverwritesTarget(uint64_t ps_hash) {
  static const std::vector<uint64_t> list = [] {
    std::vector<uint64_t> v;
    const std::string s = REXCVAR_GET(wwe2k14_overwrite_take_ps);
    for (size_t at = 0; at < s.size();) {
      size_t end = s.find(',', at);
      if (end == std::string::npos)
        end = s.size();
      if (end > at)
        v.push_back(std::strtoull(s.substr(at, end - at).c_str(), nullptr, 16));
      at = end + 1;
    }
    return v;
  }();
  return !list.empty() && std::find(list.begin(), list.end(), ps_hash) != list.end();
}
static uint64_t g_copy_fix_counts[4];  // draws without their depth, depth-only clears, depth takes, colour takes

// ---------------------------------------------------------------------------
// Heavy-frame scene scale (wwe2k14, 2026-11-13, wwe2k14_heavy_scene_scale)
// ---------------------------------------------------------------------------
// After frames of many draws (above wwe2k14_heavy_scene_draws, off again below 23/28 of it, each change held at least
// 30 frames) the main scene is drawn into the top-left wwe2k14_heavy_scene_scale percent of its targets: the targets
// keep their size, the scene's draws get a viewport and scissor that much smaller (part clears too; whole clears stay
// whole). Everything that reads the scene reads it through a resolve, and a resolve of a target holding scaled content
// is drawn stretched back to the full destination (colour bilinear, depth nearest; the hand-overs and the strip run,
// which would let textures sample the target's image as it is, are not used for it): every texture made from the
// scene is full size, so the composite, the blurs, the distortion pass that samples the mid-scene copy and the HUD
// read what they read before. No game shader reads the pixel position (out/deko3d_shaders: no gl_FragCoord in any).
//  - The main scene: the colour target and depth target bound together in the most draws of the last frame (at least
//    100 and 30% of its draws), single-sampled, the same size, at least 640x360, of a format the drawn copy takes.
//  - This frame's phase: from the frame's start, every draw or clear binding the scene colour or depth (and nothing
//    else) is scaled; once the scene's depth and its colour have both been resolved, the next draw or bind of other
//    targets ends it (the 320x180 passes, then the composite and HUD into the same colour target at full size). A
//    bind of the scene with another target before that (the viewport cannot differ per attachment), a full-size draw
//    against the scene's depth while it holds the scaled scene, or a resolve that cannot be drawn stretched stops the
//    feature for the rest of the run, logged once ([heavyscale] stopped); that frame may be wrong.
//  - Content: each target remembers the size its last write was drawn at (0: full size, else the scaled part's width
//    and height); a resolve stretches by that size, not by the scale of the frame it happens in, so a change of scale
//    between frames never stretches a target by the wrong factor, and a resolve after the composite (the front
//    buffer) is a plain copy again.
//  - Cost: the scaled frames give up the hand-overs of the scene's end resolves (console72: about 1 ms for the colour
//    copy and the drawn depth resolve), which the smaller scene must pay for first.
//
// Which frames, at what size (2026-11-13, dynamic):
//  - wwe2k14_scene_scale_auto: by the GPU's measured time a frame (video.cpp CollectGpuTime: the sum of the frame's
//    command lists' timestamp spans, gaps where the GPU waited on the CPU left out). It is read when a frame slot is
//    reused, so at a frame's end the newest sample is two frames old (frame N decides N+1 knowing N-2); after a change
//    the next kLatencySamples samples are dropped (drawn at the old size). Smoothed: the last kWindow samples under
//    kSpikeUs (load stalls), the largest and smallest left out, the rest averaged; no decision on fewer than
//    kMinSamples. Steps 100, 80, 70, 60, 50 percent, none below wwe2k14_scene_scale_min. There is no 90: the first step
//    gives up the ~1 ms of hand-overs, and 90 (0.81 of the pixels) saves about 1.4 of the 7.2 ms scene at 460 MHz,
//    nothing net; 80 (0.64) saves about 2.6 (1.6 net), 85 would net about 1.0 if the scene were all pixel work, which
//    it is not (its vertex work stays).
//    Model of a frame at scale s: T(s) = B * (1 - kSceneShare + kSceneShare * s^2 + kHandOverShare * (s < 1)), B the
//    frame at full size (kSceneShare 0.5: the scene's 7.2 of a 14 ms match frame; kHandOverShare 0.07: 1 ms of it).
//    Down: smoothed above wwe2k14_scene_scale_gpu_high_us, at least kDownDwell frames since the last change: to the
//    largest smaller step predicted at or under high - (high - low) / 4, else the floor. Up: the next larger step
//    predicted at or under wwe2k14_scene_scale_gpu_low_us in each of the last kUpRun fresh samples, at least the up
//    dwell (kUpDwell frames, doubled up to kUpDwellMax when a step down follows a step up within kBounceFrames; back to
//    kUpDwell after kCalmFrames without a step down). One step up at a time. At 100% nothing is scaled: the old path,
//    hand-overs and all. With no main scene learned the scale goes back to 100.
//  - wwe2k14_heavy_scene_draws (> 0, with wwe2k14_heavy_scene_scale < 100): frames after a frame of that many draws
//    (off again below 23/28 of it, each change held 30 frames) are drawn at wwe2k14_heavy_scene_scale at most; with
//    the auto mode too, the smaller of the two. 0: GPU time only.
REXCVAR_DEFINE_INT32(wwe2k14_heavy_scene_scale, 100, "WWE2K14",
                     "Main scene size in percent in heavy frames (wwe2k14_heavy_scene_draws), stretched back at its "
                     "resolves (100 = off)")
    .range(50, 100)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_heavy_scene_draws, 0, "WWE2K14",
                     "Draws in a frame above which the next frames draw the main scene at wwe2k14_heavy_scene_scale "
                     "at most; off again below 23/28 of it, each change held at least 30 frames (0 = off)")
    .range(0, 1000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(wwe2k14_scene_scale_auto, false, "WWE2K14",
                    "Main scene size by the GPU's measured frame time: smaller (steps 80/70/60/50%) while the GPU is "
                    "over wwe2k14_scene_scale_gpu_high_us, back up when the larger size is predicted under _low_us")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_scene_scale_min, 60, "WWE2K14",
                     "Smallest main scene size in percent of wwe2k14_scene_scale_auto")
    .range(50, 80)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_scene_scale_gpu_high_us, 15800, "WWE2K14",
                     "wwe2k14_scene_scale_auto: smoothed GPU time a frame (microseconds) above which the scene is "
                     "drawn smaller")
    .range(5000, 40000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(wwe2k14_scene_scale_gpu_low_us, 14000, "WWE2K14",
                     "wwe2k14_scene_scale_auto: GPU time a frame (microseconds) the next larger size must be predicted "
                     "under before the scene is drawn larger")
    .range(4000, 40000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace heavy {
constexpr uint32_t kHoldFrames = 30;
// The GPU-time controller (wwe2k14_scene_scale_auto).
constexpr uint32_t kSteps[] = {100, 80, 70, 60, 50};
constexpr uint32_t kStepCount = uint32_t(std::size(kSteps));
constexpr uint32_t kWindow = 8, kMinSamples = 4, kLatencySamples = 3, kSpikeUs = 40000;
constexpr uint32_t kDownDwell = 20, kUpDwell = 60, kUpDwellMax = 960, kUpRun = 30, kBounceFrames = 300,
                   kCalmFrames = 1200;
constexpr double kSceneShare = 0.5, kHandOverShare = 0.07;
struct PairCount {
  HostSurface *colour, *depth;
  u32 colour_va, depth_va;
  uint32_t draws;
};
struct State {
  int init = 0;  // 0: settings not read yet; 1 on; -1 off
  uint32_t percent = 100, on_draws = 0, off_draws = 0;
  uint32_t draws_percent = 100;  // wwe2k14_heavy_scene_scale while the draw count says heavy (100: not used)
  // wwe2k14_scene_scale_auto
  bool autoscale = false;
  uint32_t floor_step = 0;  // index of the smallest step allowed
  uint32_t step = 0;        // index into kSteps
  double high_us = 0.0, low_us = 0.0, down_to_us = 0.0;
  uint32_t samples[kWindow] = {}, sample_count = 0, sample_next = 0, skip = 0;
  double smoothed_us = 0.0;
  uint64_t last_change = 0, last_up = 0, last_down = 0;
  uint32_t up_dwell = kUpDwell, up_run = 0;
  uint64_t step_frames[kStepCount] = {}, changes = 0, ups = 0, downs = 0;
  double smoothed_sum = 0.0;
  uint64_t smoothed_n = 0;
  // The main scene (learned), its size and the scaled part, host pixels.
  HostSurface *colour = nullptr, *depth = nullptr;
  u32 colour_va = 0, depth_va = 0;
  uint64_t epoch = 0;
  uint32_t w = 0, h = 0, sw = 0, sh = 0;
  float fx = 1.0f, fy = 1.0f;
  bool active = false;  // frames scaled (the draw-count hysteresis)
  uint32_t hold = 0;
  bool phase = false;           // this frame: binds of the scene are scaled
  bool colour_resolved = false, depth_resolved = false;  // this frame: the scene's scaled colour / depth resolved
  bool closing = false;  // both: the next draw, or bind of other targets, ends the phase
  bool drew_scaled = false;
  // The size the targets' last write was drawn at: 0 x 0 full size, else the scaled part it went to (whole pixels).
  uint32_t colour_cw = 0, colour_ch = 0, depth_cw = 0, depth_ch = 0;
  bool colour_uniform = false, depth_uniform = false;  // the last write was a whole clear
  bool colour_scaled = false, depth_scaled = false;    // the last write was in the phase (its end resolves' marks)
  uint64_t frame = 0, blocked_until = 0;
  uint32_t frame_draws = 0;
  PairCount pairs[8] = {};
  uint32_t pair_count = 0, last_pair = 0;
  uint64_t frames = 0, frames_scaled = 0, stretched[2] = {}, aborts = 0, failures = 0, mixed = 0;
  uint64_t reopens = 0;  // 2026-11-14: the scene drawn on after its resolves, scaled again (HeavyReopenLocked)
  std::chrono::steady_clock::time_point last_report{};
};
State g;
// The GPU's frame times (CollectGpuTime, render thread under the state lock; atomics all the same), microseconds.
std::atomic<uint64_t> g_gpu_seq{0};
std::atomic<uint32_t> g_gpu_us[16];
// Set by ResolveStateLocked around one resolve of scaled content.
struct Stretch {
  bool on = false;
  const HostSurface *source = nullptr;  // only the resolve's own copy of it (not a hand-over made on the way)
  float fx = 1.0f, fy = 1.0f, max_x = 0.0f, max_y = 0.0f;
};
Stretch g_stretch;
bool g_no_handover = false;
}  // namespace heavy

static bool HeavyFormatOk(plume::RenderFormat f) {
  switch (f) {  // DrawResolveCopy's formats
  case plume::RenderFormat::R8G8B8A8_UNORM:
  case plume::RenderFormat::B8G8R8A8_UNORM:
  case plume::RenderFormat::R16G16B16A16_UNORM:
  case plume::RenderFormat::R16G16B16A16_FLOAT:
  case plume::RenderFormat::R16G16_UNORM:
  case plume::RenderFormat::R8G8_UNORM:
  case plume::RenderFormat::R8_UNORM:
  case plume::RenderFormat::R16_UNORM:
  case plume::RenderFormat::R16_FLOAT:
  case plume::RenderFormat::R16G16_FLOAT:
  case plume::RenderFormat::R32_FLOAT:
  case plume::RenderFormat::R32G32_FLOAT:
  case plume::RenderFormat::R32G32B32A32_FLOAT:
    return true;
  default:
    return false;
  }
}

// The settings, read once (at the first frame's end); true when on.
static bool HeavyOn() {
  heavy::State &g = heavy::g;
  if (g.init == 0) {
    g.percent = 100;
    g.draws_percent = uint32_t(std::clamp<int32_t>(REXCVAR_GET(wwe2k14_heavy_scene_scale), 50, 100));
    g.on_draws = uint32_t(std::max<int32_t>(REXCVAR_GET(wwe2k14_heavy_scene_draws), 0));
    if (!g.on_draws)
      g.draws_percent = 100;  // the draw-count trigger is off
    g.off_draws = uint32_t(uint64_t(g.on_draws) * 23 / 28);
    g.autoscale = REXCVAR_GET(wwe2k14_scene_scale_auto);
    const uint32_t min_percent = uint32_t(std::clamp<int32_t>(REXCVAR_GET(wwe2k14_scene_scale_min), 50, 80));
    g.floor_step = 1;
    for (uint32_t i = 1; i < heavy::kStepCount; ++i)
      if (heavy::kSteps[i] >= min_percent)
        g.floor_step = i;
    g.high_us = double(REXCVAR_GET(wwe2k14_scene_scale_gpu_high_us));
    g.low_us = std::min(double(REXCVAR_GET(wwe2k14_scene_scale_gpu_low_us)), g.high_us - 500.0);
    g.down_to_us = g.high_us - (g.high_us - g.low_us) / 4.0;
    g.init = -1;
    if (g.autoscale || g.draws_percent < 100) {
      if (IsDeko3D() && banjo::renut_gpu::DrawResolvesOn()) {
        g.init = 1;
        if (g.autoscale)
          RGPU_INFO("[heavyscale] on (wwe2k14_scene_scale_auto): the main scene drawn at 100/80/70/60/50% (not below "
                    "{}%) by the GPU's time a frame, stretched back at its resolves: smaller above {:.2f} ms "
                    "(to a size predicted at {:.2f} ms), larger when predicted under {:.2f} ms",
                    heavy::kSteps[g.floor_step], g.high_us / 1000.0, g.down_to_us / 1000.0, g.low_us / 1000.0);
        if (g.autoscale)  // 2026-11-14
          RGPU_WARN("[heavyscale] wwe2k14_scene_scale_auto: the GPU-time controller is not built in this tree; only "
                    "wwe2k14_heavy_scene_draws / wwe2k14_heavy_scene_scale scale the scene");
        if (g.draws_percent < 100)
          RGPU_INFO("[heavyscale] on: the main scene drawn at {}% of its size at most, stretched back at its "
                    "resolves, while frames have more than {} draws (off below {}; each change held {} frames)",
                    g.draws_percent, g.on_draws, g.off_draws, heavy::kHoldFrames);
      } else {
        RGPU_WARN("[heavyscale] the scene scale (wwe2k14_scene_scale_auto / wwe2k14_heavy_scene_scale) needs the "
                  "deko3d renderer with drawn resolves (banjo_deko3d_draw_resolves): off");
      }
    }
  }
  return g.init > 0;
}

static void HeavyDropLocked() {
  heavy::State &g = heavy::g;
  g.colour = g.depth = nullptr;
  g.colour_va = g.depth_va = 0;
  g.phase = g.colour_resolved = g.depth_resolved = g.closing = false;
  g.colour_cw = g.colour_ch = g.depth_cw = g.depth_ch = 0;
  g.colour_uniform = g.depth_uniform = false;
  g.colour_scaled = g.depth_scaled = false;
}

// The scaled part for g.percent of the learned scene (whole pixels, edges rounded alike everywhere).
static void HeavySizeLocked() {
  heavy::State &g = heavy::g;
  if (!g.w || !g.h)
    return;
  g.sw = std::clamp<uint32_t>(uint32_t((uint64_t(g.w) * g.percent + 50) / 100), 1, g.w);
  g.sh = std::clamp<uint32_t>(uint32_t((uint64_t(g.h) * g.percent + 50) / 100), 1, g.h);
  g.fx = float(g.sw) / float(g.w);
  g.fy = float(g.sh) / float(g.h);
}

// The learned targets still exist (looked up by their addresses, never read through the pointers while the surface
// epoch says one may have gone).
static void HeavyValidLocked() {
  heavy::State &g = heavy::g;
  if (!g.colour || SurfaceEpochLocked() == g.epoch)
    return;
  if (FindHostSurfaceLocked(g.colour_va) == g.colour && FindHostSurfaceLocked(g.depth_va) == g.depth)
    g.epoch = SurfaceEpochLocked();
  else
    HeavyDropLocked();
}

// The frame does not go the way the phase assumes: full size for the rest of the run (one frame may be wrong).
static void HeavyBlockLocked(const char *why) {
  heavy::State &g = heavy::g;
  g.phase = false;
  ++g.aborts;
  if (g.blocked_until != UINT64_MAX)
    RGPU_WARN("[heavyscale] stopped: {}; the main scene at full size for the rest of the run", why);
  g.blocked_until = UINT64_MAX;
}

// Whether an operation on 't' goes to the scaled part this frame (and the phase's end).
static bool HeavyScaledLocked(const Targets &t) {
  heavy::State &g = heavy::g;
  if (!g.phase)
    return false;
  HeavyValidLocked();
  if (!g.phase)
    return false;
  bool has_c = false, other_c = false;
  for (uint32_t i = 0; i < t.color_count; ++i) {
    if (!t.colors[i])
      continue;
    if (t.colors[i] == g.colour)
      has_c = true;
    else
      other_c = true;
  }
  const bool has_d = t.depth && t.depth == g.depth, other_d = t.depth && t.depth != g.depth;
  if (!has_c && !has_d) {
    if (g.closing)
      g.phase = false;  // the scene is done: full size from here on
    return false;
  }
  if (other_c || other_d) {
    if (g.closing) {
      g.phase = false;
      return false;
    }
    HeavyBlockLocked("a draw binds the main scene's target with another target");
    return false;
  }
  return true;
}

// What the targets of 't' hold after a write: 'colours' the colour targets written (bits), 'depth' the depth target;
// 'whole' a clear of all of it. The size recorded is this frame's scaled part, or 0 (full size) for a full-size write
// and for a whole clear (one value everywhere is right at any size: a resolve of it, a stretched one or not, is the
// same, and a full-size draw may test against it). A scaled write that is not whole over content of another size
// (the scale changed since, or the scene was full size, and the frame did not start with a whole clear) leaves the
// target mixed: counted ([heavyscale] "writes over content of another size").
static void HeavyWroteLocked(const Targets &t, bool scaled, u32 colours, bool depth, bool whole = false) {
  heavy::State &g = heavy::g;
  const bool part = scaled && !whole;
  const uint32_t cw = part ? g.sw : 0, ch = part ? g.sh : 0;
  const auto note = [&](uint32_t &w, uint32_t &h, bool &uniform, bool &in_phase) {
    if (part && !uniform && (w != cw || h != ch))
      ++g.mixed;
    w = cw;
    h = ch;
    uniform = whole;
    in_phase = scaled;
  };
  for (uint32_t i = 0; i < t.color_count; ++i)
    if (t.colors[i] && t.colors[i] == g.colour && (colours & (1u << i)))
      note(g.colour_cw, g.colour_ch, g.colour_uniform, g.colour_scaled);
  if (depth && t.depth && t.depth == g.depth)
    note(g.depth_cw, g.depth_ch, g.depth_uniform, g.depth_scaled);
}

// A rect in host pixels of the scene's targets, in the scaled part (edges rounded alike everywhere).
static plume::RenderRect HeavyRectLocked(const plume::RenderRect &r) {
  const heavy::State &g = heavy::g;
  const auto x = [&g](int32_t v) {
    return int32_t((int64_t(std::max(v, 0)) * g.sw + g.w / 2) / g.w);
  };
  const auto y = [&g](int32_t v) {
    return int32_t((int64_t(std::max(v, 0)) * g.sh + g.h / 2) / g.h);
  };
  return plume::RenderRect(x(r.left), y(r.top), x(r.right), y(r.bottom));
}

// A resolve of 's' that is to be stretched (its content was drawn scaled). Once both the scene's scaled depth and its
// scaled colour have been resolved this frame the scene is closed (the match frame's end: depth then colour, after the
// mid-scene colour copy; the entrances' strips: depth, then colour): the next draw, or bind of other targets, ends the
// phase. The mid-scene copy alone (colour) does not.
// 'cw' x 'ch': the size the source's content was drawn at (its own, not this frame's).
static bool HeavyStretchLocked(const HostSurface *s, uint32_t &cw, uint32_t &ch) {
  heavy::State &g = heavy::g;
  cw = ch = 0;
  if (g.init <= 0 || !s || !g.colour)
    return false;
  HeavyValidLocked();
  if (s == g.colour && g.colour_scaled) {
    g.colour_resolved = true;
    cw = g.colour_cw;
    ch = g.colour_ch;
  } else if (s == g.depth && g.depth_scaled) {
    g.depth_resolved = true;
    cw = g.depth_cw;
    ch = g.depth_ch;
  } else {
    return false;
  }
  if (g.phase && g.colour_resolved && g.depth_resolved)
    g.closing = true;
  return cw && ch;  // a whole clear's content (0 x 0): a plain copy is the same
}

static void HeavyFailedLocked(const char *what) {
  ++heavy::g.failures;
  HeavyBlockLocked(what);
}

struct HeavyStretchScope {
  // 'cw' x 'ch': the scaled part the source's content is in (HeavyStretchLocked), of the scene's g.w x g.h.
  HeavyStretchScope(bool on, const HostSurface *source, uint32_t cw, uint32_t ch) {
    const heavy::State &g = heavy::g;
    on = on && cw && ch && g.w && g.h;
    heavy::g_stretch.on = on;
    heavy::g_stretch.source = source;
    heavy::g_no_handover = on;
    if (on) {
      heavy::g_stretch.fx = float(cw) / float(g.w);
      heavy::g_stretch.fy = float(ch) / float(g.h);
      heavy::g_stretch.max_x = float(cw) - 0.5f;
      heavy::g_stretch.max_y = float(ch) - 0.5f;
    }
  }
  ~HeavyStretchScope() {
    heavy::g_stretch.on = false;
    heavy::g_stretch.source = nullptr;
    heavy::g_no_handover = false;
  }
};

// wwe2k14 (2026-11-14, heavyscale reopen): one line naming a draw (its targets, viewport, scissor, shaders, place in
// the frame and the phase's state), for the stop and the first reopens.
static void HeavyNameDrawLocked(const char *what, const Targets &t, const plume::RenderViewport &viewport,
                                const plume::RenderRect &scissor, uint64_t vs_hash, uint64_t ps_hash) {
  const heavy::State &g = heavy::g;
  std::string colours;
  for (uint32_t i = 0; i < t.color_count; ++i) {
    const HostSurface *c = t.colors[i];
    if (c)
      colours += fmt::format("{}{:08X} {}x{} fmt {}{}", colours.empty() ? "" : ", ", c->guest_va, c->width, c->height,
                             u32(c->format), c == g.colour ? " (scene)" : "");
  }
  RGPU_WARN("[heavyscale] {}: frame {} draw {} | colour [{}] depth {:08X}{} | viewport {:.0f},{:.0f} {:.0f}x{:.0f} "
            "scissor ({},{})-({},{}) | VS {:016X} PS {:016X} | scene depth holds {}x{} of {}x{}, colour {}x{}{}; "
            "resolved this frame: depth {} colour {}, closing {}",
            what, g.frame, g.frame_draws, colours, t.depth ? t.depth->guest_va : 0u,
            t.depth == g.depth ? " (scene)" : "", viewport.x, viewport.y, viewport.width, viewport.height,
            scissor.left, scissor.top, scissor.right, scissor.bottom, vs_hash, ps_hash, g.depth_cw, g.depth_ch, g.w,
            g.h, g.colour_cw, g.colour_ch, g.colour_uniform ? " (whole clear)" : "", g.depth_resolved,
            g.colour_resolved, g.closing);
}

// wwe2k14 (2026-11-14, heavyscale reopen): a draw at full size against the scene's depth while that depth holds the
// scaled scene. console78 (logs_sa2_120, 18:18:17: an entrance's first scaled frame, a new scene pair just learned)
// stopped the feature here: the game resolves the scene's depth and colour and then goes on drawing into the same
// pair (the "closing" guess - both resolved means the scene is done - is wrong in those frames). Such a draw is the
// scene going on: its depth test must be in the scaled part, so the phase is opened again (scaled; the resolves made
// in between were stretched, so whatever samples them reads full-size textures as before) when it binds the scene's
// targets only, the depth holds this frame's scaled part and the colour, if bound, holds the scaled part or a whole
// clear. Anything else (another colour target with the scene's depth, a frame not scaled) still stops the feature.
static bool HeavyReopenLocked(const Targets &t) {
  heavy::State &g = heavy::g;
  if (!g.active || g.percent >= 100 || !g.colour || g.frame < g.blocked_until)
    return false;
  if (g.depth_cw != g.sw || g.depth_ch != g.sh || !g.depth_scaled)
    return false;
  for (uint32_t i = 0; i < t.color_count; ++i) {
    if (!t.colors[i])
      continue;
    if (t.colors[i] != g.colour)
      return false;
    if (!g.colour_uniform && (g.colour_cw != g.sw || g.colour_ch != g.sh))
      return false;
  }
  g.phase = true;
  g.closing = g.colour_resolved = g.depth_resolved = false;
  ++g.reopens;
  return true;
}

// A draw into 't' with this viewport and scissor (computed and cached at full size): counted, and scaled when it is the
// scene's.
static void HeavyDrawLocked(const Targets &t, plume::RenderViewport &viewport, plume::RenderRect &scissor,
                            uint64_t vs_hash, uint64_t ps_hash) {
  heavy::State &g = heavy::g;
  ++g.frame_draws;
  if (t.color_count == 1 && t.colors[0] && t.depth) {
    HostSurface *c = t.colors[0], *d = t.depth;
    heavy::PairCount *p = nullptr;
    if (g.last_pair < g.pair_count && g.pairs[g.last_pair].colour == c && g.pairs[g.last_pair].depth == d) {
      p = &g.pairs[g.last_pair];
    } else {
      for (uint32_t i = 0; i < g.pair_count && !p; ++i) {
        if (g.pairs[i].colour == c && g.pairs[i].depth == d) {
          p = &g.pairs[i];
          g.last_pair = i;
        }
      }
      if (!p && g.pair_count < std::size(g.pairs)) {
        g.pairs[g.pair_count] = heavy::PairCount{c, d, c->guest_va, d->guest_va, 0};
        g.last_pair = g.pair_count;
        p = &g.pairs[g.pair_count++];
      }
    }
    if (p)
      ++p->draws;
  }
  // The scene's end resolves were made: the first draw after them is the post-processing's (the clears in between,
  // the strips' clear-after, stay in the scaled part).
  if (g.closing)
    g.phase = false;
  bool scaled = HeavyScaledLocked(t);
  // A full-size draw against the scene's depth while it holds the scaled scene: the scene went on after the phase
  // ended (opened again, HeavyReopenLocked), or a pass tests it at full size (wrong this frame; never again).
  // 2026-11-14: content drawn at the full size (a "scaled" part of w x h) is not scaled.
  if (!scaled && t.depth && t.depth == g.depth && g.depth_cw && (g.depth_cw != g.w || g.depth_ch != g.h) &&
      g.blocked_until != UINT64_MAX) {
    if (HeavyReopenLocked(t)) {
      scaled = true;
      static uint32_t logged = 0;
      if (logged++ < 8)
        HeavyNameDrawLocked("the scene went on after its resolves: scaled again", t, viewport, scissor, vs_hash,
                            ps_hash);
    } else {
      HeavyNameDrawLocked("stopping at", t, viewport, scissor, vs_hash, ps_hash);
      HeavyBlockLocked("a full-size draw used the main scene's depth while it held the scaled scene");
    }
  }
  HeavyWroteLocked(t, scaled, ~0u, true);
  if (!scaled)
    return;
  g.drew_scaled = true;
  viewport.x *= g.fx;
  viewport.y *= g.fy;
  viewport.width *= g.fx;
  viewport.height *= g.fy;
  scissor = HeavyRectLocked(scissor);
}

// At the end of a frame (render thread, AdvanceStreamCacheFrameLocked): learn the scene, decide the next frame.
static void HeavyFrameLocked() {
  if (!HeavyOn())
    return;
  heavy::State &g = heavy::g;
  ++g.frame;
  ++g.frames;
  if (g.drew_scaled) {
    ++g.frames_scaled;
    ::wwe2k14::stageprof::SpikeCount(::wwe2k14::stageprof::kSpScaled);  // wwe2k14 (2026-11-14): wwe2k14_spike_ms
  }
  const heavy::PairCount *best = nullptr;
  for (uint32_t i = 0; i < g.pair_count; ++i)
    if (!best || g.pairs[i].draws > best->draws)
      best = &g.pairs[i];
  if (best && best->draws >= 100 && uint64_t(best->draws) * 10 >= uint64_t(g.frame_draws) * 3 &&
      (best->colour != g.colour || best->depth != g.depth)) {
    HostSurface *c = FindHostSurfaceLocked(best->colour_va), *d = FindHostSurfaceLocked(best->depth_va);
    if (c && d && c == best->colour && d == best->depth && c->texture && d->texture && !c->depth && d->depth &&
        c->width >= 640 && c->height >= 360 && d->width == c->width && d->height == c->height &&
        c->samples == plume::RenderSampleCount::COUNT_1 && d->samples == plume::RenderSampleCount::COUNT_1 &&
        c->scale.code == 0 && d->scale.code == 0 && HeavyFormatOk(c->format)) {
      HeavyDropLocked();
      g.colour = c;
      g.depth = d;
      g.colour_va = best->colour_va;
      g.depth_va = best->depth_va;
      g.epoch = SurfaceEpochLocked();
      g.w = c->width;
      g.h = c->height;
      g.sw = std::max<uint32_t>(1, uint32_t((uint64_t(g.w) * g.percent + 50) / 100));
      g.sh = std::max<uint32_t>(1, uint32_t((uint64_t(g.h) * g.percent + 50) / 100));
      g.fx = float(g.sw) / float(g.w);
      g.fy = float(g.sh) / float(g.h);
      static uint32_t logged = 0;
      if (logged++ < 16)  // 2026-11-14 reconcile: the heavy-frame size (draws_percent), not the current one
        RGPU_INFO("[heavyscale] main scene: colour {:08X} {}x{} format {}, depth {:08X} ({} of {} draws); {}x{} in "
                  "heavy frames", g.colour_va, g.w, g.h, u32(c->format), g.depth_va, best->draws, g.frame_draws,
                  uint32_t((uint64_t(g.w) * g.draws_percent + 50) / 100),
                  uint32_t((uint64_t(g.h) * g.draws_percent + 50) / 100));
    }
  }
  HeavyValidLocked();
  if (g.colour && (g.colour->width != g.w || g.colour->height != g.h || g.depth->width != g.w ||
                   g.depth->height != g.h))
    HeavyDropLocked();  // rebuilt at another size: learned again
  if (g.hold)
    --g.hold;
  // wwe2k14 (2026-11-14, s-camera-cut-spikes cause 3): on at once whenever the count crosses on_draws (a heavy shot
  // returning within the off hold drew at 100% until it ran out); the 30-frame hold now only delays turning off.
  if (!g.active && g.frame_draws > g.on_draws) {
    g.active = true;
    g.hold = heavy::kHoldFrames;
  } else if (!g.hold && g.active && g.frame_draws < g.off_draws) {
    g.active = false;
    g.hold = heavy::kHoldFrames;
  }
  // wwe2k14 (2026-11-14): the size of the frames to come. Before, g.percent stayed 100 (never set from the setting):
  // console78/79 logged "drew the main scene at 100% (1280x720)" - the phase ran at full size, giving up the end
  // resolves' hand-overs (stretched resolves at a factor of 1) for nothing. The GPU-time controller
  // (wwe2k14_scene_scale_auto) is not built: only the draw-count trigger sets the size; no phase at 100.
  const uint32_t want = g.active ? g.draws_percent : 100;
  if (want != g.percent) {
    g.percent = want;
    HeavySizeLocked();
  }
  g.phase = g.active && g.percent < 100 && g.colour && g.frame >= g.blocked_until;
  g.colour_resolved = g.depth_resolved = g.closing = false;
  ::wwe2k14::stageprof::g_spike_hold.store(g.active ? g.hold : 0, std::memory_order_relaxed);  // wwe2k14_spike_ms
  g.drew_scaled = false;
  g.frame_draws = 0;
  g.pair_count = 0;
  g.last_pair = 0;
  const auto now = std::chrono::steady_clock::now();
  if (g.last_report == std::chrono::steady_clock::time_point{})
    g.last_report = now;
  const double since = std::chrono::duration<double>(now - g.last_report).count();
  if (since >= 10.0) {
    RGPU_INFO("[heavyscale] {:.1f} s: {} of {} frames drew the main scene at {}% ({}x{}); stretched resolves: {} "
              "colour, {} depth; {} stop events ({} of them a resolve that could not stretch); {} reopens, {} writes "
              "over content of another size{}",
              since, g.frames_scaled, g.frames, g.draws_percent, uint32_t((uint64_t(g.w) * g.draws_percent + 50) / 100),
              uint32_t((uint64_t(g.h) * g.draws_percent + 50) / 100), g.stretched[0], g.stretched[1], g.aborts,
              g.failures, g.reopens, g.mixed, g.blocked_until == UINT64_MAX ? "; stopped for the run" : "");
    g.frames = g.frames_scaled = g.stretched[0] = g.stretched[1] = g.aborts = g.failures = g.reopens = g.mixed = 0;
    g.last_report = now;
  }
}

// wwe2k14 (2026-11-11, wwe2k14_gpu_resolve_split): the GPU profile's resolve time by copy: what kind (a resolve the
// hand-over did not take, or a handed-over one made after all when its target was bound again), which way (drawn or
// the copy engine), the source target's size, the destination and the rect. Diagnostics, as banjo_renut_diag_gpu_shaders.
REXCVAR_DEFINE_BOOL(wwe2k14_gpu_resolve_split, false, "WWE2K14",
                    "Diagnostics: the GPU profile's resolve and copy time per copy (kind, sizes, destination)");
static bool ResolveSplitOn() {
  static const bool on = REXCVAR_GET(wwe2k14_gpu_resolve_split);
  return on;
}
static const char *g_split_why = "resolve";  // "materialise" while a handed-over resolve is made after all
static void ResolveSplitMark(const char *kind, const HostSurface *s, const HostTexture *d, uint32_t w, uint32_t h) {
  if (!ResolveSplitOn() || !gpu_profile::Timed())
    return;
  const uint64_t k = (uint64_t(d->guest_va) << 32) ^ (uint64_t(s->width) << 20) ^ (uint64_t(s->height) << 8) ^
                     (uint64_t(w) << 44) ^ (uint64_t(h) << 52) ^ uint64_t(uintptr_t(kind)) ^
                     (uint64_t(uintptr_t(g_split_why)) << 1);
  static std::unordered_map<uint64_t, uint32_t> labels;
  auto it = labels.find(k);
  if (it == labels.end()) {
    const std::string name = fmt::format("{} {}: {}x{} fmt {} -> {:08X} {}x{}, rect {}x{}", g_split_why, kind, s->width,
                                         s->height, u32(s->format), d->guest_va, d->width, d->height, w, h);
    it = labels.emplace(k, gpu_profile::Label(name)).first;
  }
  gpu_profile::Mark(State(), it->second);
}

// ---------------------------------------------------------------------------
// Strip hand-over (wwe2k14, 2026-11-10, wwe2k14_strip_handover)
// ---------------------------------------------------------------------------
// WWE 2K14 ends a frame by resolving its 1280x736 scene (colour, and depth) into 1280x720 textures as four full-height
// strips 320 wide, left to right, each colour strip but the last with "clear after". The hand-overs (below) take whole
// resolves only, so all of it was copied: two full-screen colour copies and a drawn depth resolve a frame. With this:
//  - the scene targets' host images are 720 high (surfaces.cpp, SceneHeight), the destinations' size;
//  - a destination that has once been filled by a whole run of strips with no write of the target between them
//    (HostTexture::strip_ok, learned on the copies) is handed the whole target at the first strip of each later run,
//    and the strips after it do nothing while it still holds that image;
//  - the strips' clears are held back (g_strip_clears) instead of binding the target, which would make the copy after
//    all: the next whole colour clear of the target drops them (the game's frame starts with one), and anything else
//    that binds the target or reads it makes them first, in order.
// A run that does not go the learned way costs nothing but the saving: a bind of the target copies the image as it
// is then (as a whole resolve would have), and later strips are copied as before.
static bool StripOn() { return StripHandOverOn(); }  // the setting is render/surfaces.cpp's
struct StripClear {
  HostSurface *surface;
  plume::RenderRect rect;
  u32 flags;
  float color[4];
  float depth;
  u32 stencil;
};
static std::vector<StripClear> g_strip_clears;
static uint64_t g_strip_counts[6];  // starts, skipped strips, clears held, clears made, clears dropped, starts refused
void ClearTargets(const Targets &t, u32 flags, const plume::RenderRect &rect, const float color[4], float depth,
                  u32 stencil);
// The held clears of 'surface', made now (each binds it: its destinations are copied first).
static void MakeStripClearsLocked(HostSurface *surface) {
  if (g_strip_clears.empty())
    return;
  std::vector<StripClear> mine;
  for (auto it = g_strip_clears.begin(); it != g_strip_clears.end();) {
    if (it->surface == surface) {
      mine.push_back(*it);
      it = g_strip_clears.erase(it);
    } else {
      ++it;
    }
  }
  for (const StripClear &c : mine) {
    Targets t;
    t.colors[t.color_count++] = surface;
    t.width = surface->width;
    t.height = surface->height;
    t.scale = surface->scale;
    ++g_strip_counts[3];
    ClearTargets(t, c.flags, c.rect, c.color, c.depth, c.stencil);
  }
}
static void DropStripClearsLocked(HostSurface *surface) {
  if (g_strip_clears.empty())
    return;
  g_strip_counts[4] += std::erase_if(g_strip_clears, [surface](const StripClear &c) { return c.surface == surface; });
}
// Diagnostics: the counters every 600 frames, and the part-width resolves that are not taken as strips (each kind once).
static void StripReportLocked(const HostSurface *s, const HostTexture *d, const ClearRect &src, i32 dest_x, i32 dest_y,
                              u32 flags, bool strip, const char *what) {
  static uint64_t last = 0;
  const uint64_t frame = TextureFrameLocked();
  if (frame >= last + 600) {
    last = frame;
    RGPU_INFO("[strip] frame {}: {} runs handed over ({} refused), {} strips not copied, clears: {} held, {} made "
              "after all, {} dropped at a whole clear",
              frame, g_strip_counts[0], g_strip_counts[5], g_strip_counts[1], g_strip_counts[2], g_strip_counts[3],
              g_strip_counts[4]);
  }
  if (strip || src.x2 - src.x1 >= int32_t(s->width))
    return;
  static std::vector<uint64_t> seen;
  const uint64_t key = (uint64_t(s->guest_va) << 32) ^ d->guest_va ^ (uint64_t(src.x1) << 48) ^ (uint64_t(flags) << 20);
  if (seen.size() >= 24 || std::find(seen.begin(), seen.end(), key) != seen.end())
    return;
  seen.push_back(key);
  RGPU_INFO("[strip] not a strip ({}): {:08X} {}x{} samples {} -> {:08X} {}x{}, rect ({},{})-({},{}) at ({},{}), "
            "flags {:X}",
            what, s->guest_va, s->width, s->height, u32(s->samples), d->guest_va, d->width, d->height, src.x1, src.y1,
            src.x2, src.y2, dest_x, dest_y, flags);
}
enum class StripStep { None, Start, Skip };
// What this resolve of 'src' of target 's' into 'd' is of a run of strips. 'strip': a full-height strip at its own
// place into a destination of the target's size. 'held': 'd' holds the target's image as it is now. 'clears': the
// resolve clears the strip after (one more write of the target, while learning).
static StripStep StripStepLocked(const HostSurface *s, HostTexture *d, const ClearRect &src, bool strip, bool held,
                                 bool clears) {
  if (!strip)
    return StripStep::None;
  const int32_t width = int32_t(s->width);
  static uint32_t logged = 0;
  if (src.x1 == 0) {
    if (d->strip_ok == 1 && d->strip_next != width) {
      d->strip_ok = 2;
      if (logged++ < 16)
        RGPU_WARN("[strip] {:08X} -> {:08X}: the last run stopped at x {}: copied from now on", s->guest_va,
                  d->guest_va, d->strip_next);
    }
    d->strip_next = src.x2;
    if (d->strip_ok == 1)
      return StripStep::Start;
    d->strip_writes = s->writes + (clears ? 1 : 0);
    d->strip_generation = s->generation;
    return StripStep::None;
  }
  if (d->strip_next != src.x1)
    return StripStep::None;
  if (d->strip_ok == 1) {
    d->strip_next = src.x2;
    return held ? StripStep::Skip : StripStep::None;
  }
  if (d->strip_ok == 0) {
    if (s->writes == d->strip_writes && s->generation == d->strip_generation) {
      d->strip_next = src.x2;
      d->strip_writes = s->writes + (clears ? 1 : 0);
      if (src.x2 == width) {
        d->strip_ok = 1;
        if (logged++ < 16)
          RGPU_INFO("[strip] {:08X} ({}x{}{}) -> {:08X}: a whole run of strips seen: handed over from now on",
                    s->guest_va, s->width, s->height, s->depth ? " depth" : "", d->guest_va);
      }
    } else {
      d->strip_next = -1;  // the target was written between two strips: not this run
    }
  }
  return StripStep::None;
}

bool BindTargets(const Targets &t) {
  if (!g_strip_clears.empty()) {  // wwe2k14_strip_handover: the held clears of a target bound again come first
    for (uint32_t i = 0; i < t.color_count; ++i)
      if (t.colors[i])
        MakeStripClearsLocked(t.colors[i]);
  }
  if (t.depth && t.depth->handed)
    DepthHandOverBeforeBindLocked(t.depth, nullptr, 0);  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover)
  for (uint32_t i = 0; i < t.color_count; ++i) {  // sa2-nx (2026-10-28, sa2_renut_colour_handover)
    if (t.colors[i] && t.colors[i]->handed)
      ColourHandOverBeforeBindLocked(t.colors[i], false);
  }
  // banjo-nx: with banjo_renut_diag_gpu_shaders the draw marks its own label (ShaderProfileLabel), the pass's name
  // in it, which saves a timestamp a draw.
  if (!banjo::renut_gpu::DiagGpuShadersOn() && gpu_profile::Timed())
    gpu_profile::Mark(State(), TargetsProfileLabel(t));
  for (uint32_t i = 0; i < t.color_count; ++i)
    TransitionSurfaceLocked(t.colors[i], plume::RenderTextureLayout::COLOR_WRITE);
  if (t.depth)
    TransitionSurfaceLocked(t.depth, plume::RenderTextureLayout::DEPTH_WRITE);
  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): the last bind's framebuffer again for the same surfaces while no target
  // was built, retired or rebound (their generations with it) and no framebuffer retired: GetFramebufferLocked would
  // find that one.
  struct FramebufferReuse {
    HostSurface *colors[d3d::kMaxRenderTargets] = {};
    uint32_t count = 0;
    HostSurface *depth = nullptr;
    uint64_t surface_epoch = 0, framebuffer_epoch = 0;
    plume::RenderFramebuffer *framebuffer = nullptr;
  };
  static FramebufferReuse last;
  static const bool fb_reuse = REXCVAR_GET(sa2_renut_chain_reuse);
  static const bool fb_verify = fb_reuse && REXCVAR_GET(sa2_renut_chain_reuse_verify);
  const uint64_t surface_epoch = SurfaceEpochLocked(), framebuffer_epoch = FramebufferEpochLocked();
  bool same = fb_reuse && last.framebuffer && last.count == t.color_count && last.depth == t.depth &&
              last.surface_epoch == surface_epoch && last.framebuffer_epoch == framebuffer_epoch;
  for (uint32_t i = 0; same && i < t.color_count; ++i)
    same = last.colors[i] == t.colors[i];
  plume::RenderFramebuffer *framebuffer = nullptr;
  if (same) {
    framebuffer = last.framebuffer;
    if (fb_verify) {
      plume::RenderFramebuffer *made = GetFramebufferLocked(t.colors, t.color_count, t.depth);
      if (made != framebuffer) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused framebuffer differs from the one looked up");
        framebuffer = made;
      }
    }
  } else {
    framebuffer = GetFramebufferLocked(t.colors, t.color_count, t.depth);
    if (fb_reuse) {
      for (uint32_t i = 0; i < d3d::kMaxRenderTargets; ++i)
        last.colors[i] = i < t.color_count ? t.colors[i] : nullptr;
      last.count = t.color_count;
      last.depth = t.depth;
      last.surface_epoch = SurfaceEpochLocked();
      last.framebuffer_epoch = FramebufferEpochLocked();
      last.framebuffer = framebuffer;
    }
  }
  if (!framebuffer)
    return false;
  if (banjo::renut_gpu::ResolveTraceOn() && g_bound.framebuffer != framebuffer) {
    RGPU_INFO("[trace] targets: {} draws before; now {} colour {:08X} {:08X} ({}x{} fmt {} samples {}), depth {:08X} "
              "({}x{} samples {})",
              g_trace_draws, t.color_count, t.color_count ? t.colors[0]->guest_va : 0,
              t.color_count > 1 ? t.colors[1]->guest_va : 0, t.color_count ? t.colors[0]->width : 0,
              t.color_count ? t.colors[0]->height : 0, t.color_count ? u32(t.colors[0]->format) : 0,
              t.color_count ? u32(t.colors[0]->samples) : 0, t.depth ? t.depth->guest_va : 0,
              t.depth ? t.depth->width : 0, t.depth ? t.depth->height : 0, t.depth ? u32(t.depth->samples) : 0);
    g_trace_draws = 0;
  }
  if (g_bound.framebuffer != framebuffer) {
    State().command_list->setFramebuffer(framebuffer);
    g_bound.framebuffer = framebuffer;
  }
  return true;
}

// A draw's host viewport and scissor. The game's D3D sets the viewport one of
// two ways (N&B database):
// - D3DDevice_SetViewport (0x82222F20) writes scale w/2, -h/2, maxZ - minZ
//   and offset x + w/2, y + h/2, minZ, all enabled in PA_CL_VTE_CNTL: the
//   host viewport is that rectangle, and the shaders pass positions through.
// - D3DRS_VIEWPORTENABLE false (SetRenderState_ViewportEnable, 0x82205A80)
//   disables the transform (and clipping): the vertices are in pixels. The
//   host viewport then covers the target, and the vertex shader maps the
//   pixels to clip space itself (screen_space; any enabled part of the
//   transform comes along as screen_scale / screen_offset).
struct ViewportState {
  // Host pixels (Targets::scale).
  plume::RenderViewport viewport;
  plume::RenderRect scissor;
  // The viewport's size in guest pixels, which screen-space positions and
  // point sizes are in.
  float guest_size[2] = {};
  bool screen_space = false;
  float screen_scale[2] = {1.0f, 1.0f};
  float screen_offset[2] = {0.0f, 0.0f};
  // Guest pixels (Renut upstream 574b488): the pixel position (VPOS) the GPU gives the pixel shader is in the
  // coordinates of the EDRAM it renders to. While tiling that is one tile, and N&B adds the tile's corner back from a
  // per-tile constant (the deferred shadow pass, vs_f6965212d74a7552 / ps_d86a35e4f2b956b3: c0.x = 384 in the lower
  // tile). The host renders every tile into one target, so a draw predicated to one tile has its position made
  // relative to that tile.
  float pixel_origin[2] = {0.0f, 0.0f};
};

// The screen rect of the one tile a draw is predicated to while tiling
// (SetTilesLocked); false for a draw that runs in more tiles, or none.
bool PredicatedTile(const GuestDevice &device, ClearRect &rect) {
  if (g_tiles.size() < 2)
    return false;
  u32 mask = device.U32(d3d::kDeviceOffsetPredication);
  mask = (mask ? mask : ~0u) & g_replay_predication;
  int32_t tile = -1;
  for (size_t i = 0; i < g_tiles.size() && i < 16; ++i) {
    if (!(mask & (3u << (2 * i))))
      continue;
    if (tile >= 0)
      return false;
    tile = int32_t(i);
  }
  if (tile < 0)
    return false;
  rect = g_tiles[tile];
  return true;
}

ViewportState ComputeViewportSlow(const GuestDevice &device, const Targets &t);

// banjo-nx (2026-10-19, render-thread proposal 8): the last draw's viewport again when everything ComputeViewportSlow
// reads is the same: the device words (VteControl, the six viewport values, ModeControl, WindowOffset, the window
// scissor, 0x29C0), the predicated tile (worked out first: it reads the replay's predication and the tiles), the
// targets' sizes and scale, and the half-pixel switch.
ViewportState ComputeViewport(const GuestDevice &device, const Targets &t) {
  const d3d::Device &dev = device.dev();
  const d3d::ValuesPacket &v = dev.m_ValuesPacket;
  ClearRect tile{};
  const bool one_tile = PredicatedTile(device, tile);
  u32 key[24];
  key[0] = dev.m_ControlPacket.VteControl;
  std::memcpy(&key[1], &v.VportXScale, 4);
  std::memcpy(&key[2], &v.VportXOffset, 4);
  std::memcpy(&key[3], &v.VportYScale, 4);
  std::memcpy(&key[4], &v.VportYOffset, 4);
  std::memcpy(&key[5], &v.VportZScale, 4);
  std::memcpy(&key[6], &v.VportZOffset, 4);
  key[7] = u32(dev.m_ControlPacket.ModeControl);
  key[8] = dev.m_WindowPacket.WindowOffset;
  key[9] = dev.m_WindowPacket.WindowScissorTL;
  key[10] = dev.m_WindowPacket.WindowScissorBR;
  key[11] = device.U32(0x29C0);
  key[12] = u32(one_tile) | (banjo::renut_gpu::HalfPixelOffsetOn() ? 2u : 0u);
  key[13] = one_tile ? u32(tile.x1) : 0;
  key[14] = one_tile ? u32(tile.y1) : 0;
  key[15] = one_tile ? u32(tile.x2) : 0;
  key[16] = one_tile ? u32(tile.y2) : 0;
  key[17] = t.width;
  key[18] = t.height;
  key[19] = t.guest_width;
  key[20] = t.guest_height;
  key[21] = t.scale.code;
  key[22] = 0;
  key[23] = 0;
  static u32 last_key[24];
  static ViewportState last;
  static bool valid = false;
  if (valid && std::memcmp(key, last_key, sizeof(key)) == 0)
    return last;
  last = ComputeViewportSlow(device, t);
  std::memcpy(last_key, key, sizeof(key));
  valid = true;
  return last;
}

ViewportState ComputeViewportSlow(const GuestDevice &device, const Targets &t) {
  const d3d::Device &dev = device.dev();
  const u32 vte = dev.m_ControlPacket.VteControl;
  const d3d::ValuesPacket &v = dev.m_ValuesPacket;
  const float xs = (vte & 0x01) ? float(v.VportXScale) : 1.0f;
  float xo = (vte & 0x02) ? float(v.VportXOffset) : 0.0f;
  const float ys = (vte & 0x04) ? float(v.VportYScale) : 1.0f;
  float yo = (vte & 0x08) ? float(v.VportYOffset) : 0.0f;
  const float zs = (vte & 0x10) ? float(v.VportZScale) : 1.0f;
  const float zo = (vte & 0x20) ? float(v.VportZOffset) : 0.0f;

  // PA_SU_SC_MODE_CNTL.vtx_window_offset_enable adds PA_SC_WINDOW_OFFSET.
  int32_t wx = 0, wy = 0;
  if (u32(dev.m_ControlPacket.ModeControl) & 0x10000) {
    const u32 offset = dev.m_WindowPacket.WindowOffset;
    wx = int32_t(offset << 17) >> 17;
    wy = int32_t(offset << 1) >> 17;
    xo += float(wx);
    yo += float(wy);
  }
  // A draw predicated to one tile renders into that tile's EDRAM only, which
  // the GPU resolves to the tile's rect of the screen: it is cut to the rect.
  // Most such draws are in the tile's own coordinates, a viewport the size of
  // the tile-sized surface (N&B's per-tile scene command buffers: the vehicle
  // parts), which the host offsets to the rect. A viewport larger than that
  // surface addresses the whole screen (N&B's water, sub_823BA3A8, drawn once
  // per tile with a full-screen viewport and that tile's constants): it stays.
  ClearRect tile_rect{};
  const bool one_tile = PredicatedTile(device, tile_rect);
  const bool screen_wide = one_tile && (vte & 0x0F) == 0x0F && t.guest_width && t.guest_height &&
                           (2.0f * xs > float(t.guest_width) + 0.5f ||
                            -2.0f * ys > float(t.guest_height) + 0.5f);
  const bool tile_local = one_tile && !screen_wide;
  int32_t tx = 0, ty = 0;
  if (tile_local) {
    tx = tile_rect.x1;
    ty = tile_rect.y1;
  }
  xo += float(tx);
  yo += float(ty);

  ViewportState vs;
  if (one_tile) {  // Renut upstream 574b488 (the Jinjo Bingo silhouette)
    vs.pixel_origin[0] = float(tile_rect.x1);
    vs.pixel_origin[1] = float(tile_rect.y1);
  }
  const float min_z = std::clamp(zo, 0.0f, 1.0f), max_z = std::clamp(zo + zs, 0.0f, 1.0f);
  // banjo-nx (2026-10-18, banjo_renut_half_pixel_offset): PA_SU_VTX_CNTL.pix_center (device 0x29C0 bit 0, which
  // D3DRS_HALFPIXELOFFSET sets) 0 puts the pixel centres at integer window coordinates (D3D9's), so the GPU's window
  // positions are the host's plus half a pixel, as Xenia offsets the viewport (draw_util). Without it everything drew
  // half a pixel up-left; the depth of field's 320x180 passes, whose blur taps are one-sided, shifted their result a
  // whole texel: the orange halo above Kazooie's crest. Not in the scissor (whole pixels).
  const float pixel_center = (banjo::renut_gpu::HalfPixelOffsetOn() && !(device.U32(0x29C0) & 1)) ? 0.5f : 0.0f;
  // SetViewport's rectangle back from its scale and offset: x = offset - scale
  // and width = 2 * scale; y = offset + scale and height = -2 * scale (the
  // scale is negative: y goes down).
  vs.screen_space = (vte & 0x0F) != 0x0F || !(xs > 0.0f) || !(ys < 0.0f);
  if (!vs.screen_space) {
    vs.viewport = plume::RenderViewport(xo + pixel_center - xs, yo + pixel_center + ys, 2.0f * xs, -2.0f * ys,
                                        min_z, max_z);
  } else {
    vs.viewport = plume::RenderViewport(0.0f, 0.0f, float(t.width), float(t.height), min_z, max_z);
    vs.screen_scale[0] = xs;
    vs.screen_scale[1] = ys;
    vs.screen_offset[0] = xo + pixel_center;
    vs.screen_offset[1] = yo + pixel_center;
  }

  // PA_SC_WINDOW_SCISSOR_TL/BR: x 0-14, y 16-30.
  const u32 tl = dev.m_WindowPacket.WindowScissorTL;
  const u32 br = dev.m_WindowPacket.WindowScissorBR;
  int32_t sx1 = int32_t(tl & 0x7FFF) + wx + tx, sy1 = int32_t((tl >> 16) & 0x7FFF) + wy + ty;
  int32_t sx2 = int32_t(br & 0x7FFF) + wx + tx, sy2 = int32_t((br >> 16) & 0x7FFF) + wy + ty;
  // A target grown for tiling: D3D bounds the window scissor by the tile-sized
  // surface, and the GPU applies it per tile in window coordinates, so across
  // the tiles that bound covers the whole target (a one-tile draw is cut to
  // its tile below; one in tile coordinates has the bound offset there).
  if (!tile_local && t.guest_width && t.width > t.guest_width && sx2 >= int32_t(t.guest_width))
    sx2 = int32_t(t.width);
  if (!tile_local && t.guest_height && t.height > t.guest_height &&
      sy2 >= int32_t(t.guest_height))
    sy2 = int32_t(t.height);
  // A screen-space draw's clip space spans the whole target: what a partly
  // enabled transform would clip is cut by the scissor instead.
  if (vs.screen_space && (vte & 0x0F) == 0x0F) {
    sx1 = std::max(sx1, int32_t(std::floor(xo - std::fabs(xs))));
    sx2 = std::min(sx2, int32_t(std::ceil(xo + std::fabs(xs))));
    sy1 = std::max(sy1, int32_t(std::floor(yo - std::fabs(ys))));
    sy2 = std::min(sy2, int32_t(std::ceil(yo + std::fabs(ys))));
  }
  if (one_tile) {
    sx1 = std::max(sx1, tile_rect.x1);
    sy1 = std::max(sy1, tile_rect.y1);
    sx2 = std::min(sx2, tile_rect.x2);
    sy2 = std::min(sy2, tile_rect.y2);
  }
  sx1 = std::clamp(sx1, 0, int32_t(t.width));
  sy1 = std::clamp(sy1, 0, int32_t(t.height));
  sx2 = std::clamp(sx2, sx1, int32_t(t.width));
  sy2 = std::clamp(sy2, sy1, int32_t(t.height));

  // All of the above is in guest pixels; the host targets are t.scale times
  // that. Depth is not scaled.
  vs.guest_size[0] = vs.viewport.width;
  vs.guest_size[1] = vs.viewport.height;
  const float scale = t.scale.Factor();
  vs.viewport.x *= scale;
  vs.viewport.y *= scale;
  vs.viewport.width *= scale;
  vs.viewport.height *= scale;
  vs.scissor = ScaleRect(plume::RenderRect(sx1, sy1, sx2, sy2), t.scale);
  return vs;
}

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

// Where a draw's float constant registers are (ReplayConstants).
struct FloatConstants {
  const u8 *state = nullptr;
  const u8 *running = nullptr;  // null: all in 'state'
  uint64_t set = 0;
  u32 offset = 0;  // of VertexShaderF or PixelShaderF in the device layout
  uint64_t *dirty = nullptr;    // ReplayConstants::vs_dirty / ps_dirty
  uint64_t replay = 0;

  const u8 *Register(u32 r) const {
    const bool own = !running || ((set >> (63 - r / 4)) & 1);
    return (own ? state : running) + offset + r * 16;
  }
};

FloatConstants DrawFloatConstants(const u8 *state, const ReplayConstants *replay, bool pixel) {
  FloatConstants c;
  c.state = state;
  c.offset = u32(offsetof(d3d::Device, m_Constants)) +
             u32(pixel ? offsetof(d3d::Constants, PixelShaderF) : offsetof(d3d::Constants, VertexShaderF));
  if (replay) {
    c.running = replay->running;
    c.set = pixel ? replay->ps_set : replay->vs_set;
    c.dirty = pixel ? replay->ps_dirty : replay->vs_dirty;
    c.replay = c.dirty ? replay->replay : 0;
  }
  return c;
}

// Float constants go by groups of four registers (64 bytes): the unit m_Pending
// marks dirty, and the one a replayed draw takes from its snapshot or from the
// running device (FloatConstants::Register), so a group's bytes are contiguous.
// Bit 63 - group, as in m_Pending.
constexpr u32 kConstantGroupBytes = 4 * 16;

// The groups holding a register the shader reads.
uint64_t UsedGroups(const u32 used[8]) {
  uint64_t groups = 0;
  for (u32 word = 0; word < 8; ++word) {
    for (u32 bits = used[word]; bits;) {
      const u32 k = u32(std::countr_zero(bits)) / 4;
      groups |= uint64_t(1) << (63 - (word * 8 + k));
      bits &= ~(0xFu << (k * 4));
    }
  }
  return groups;
}

// banjo-nx (2026-10-19, render-thread proposal 12): UsedGroups and the registers of those groups (an upload's 'valid')
// once per shader: 'used' is a shader's ShaderCacheEntry::floatConstants (static) or one of the two static masks, so
// its address names it.
struct GroupSummary {
  const u32 *used = nullptr;
  uint64_t groups = 0;
  u32 valid[8] = {};
  // banjo-nx (2026-10-19, render-thread proposal 10): the bytes an upload must hold for the shader: all 257 registers
  // (with the zero register 256 that indexed reads past the end reach) when it indexes (every register marked used),
  // else up to its last group.
  uint32_t bytes = 0;
};
GroupSummary g_group_summaries[512];

const GroupSummary &SummaryOf(const u32 used[8]) {
  const uintptr_t a = reinterpret_cast<uintptr_t>(used);
  GroupSummary &g = g_group_summaries[((a >> 3) ^ (a >> 12)) & 511];
  if (g.used != used) {
    g.groups = UsedGroups(used);
    for (u32 word = 0; word < 8; ++word) {
      const u32 word_groups = u32(g.groups >> (56 - word * 8)) & 0xFFu;  // group word * 8 at bit 7
      u32 valid = 0;
      for (u32 k = 0; k < 8; ++k) {
        if ((word_groups >> (7 - k)) & 1)
          valid |= 0xFu << (k * 4);
      }
      g.valid[word] = valid;
    }
    bool all = true;
    for (u32 word = 0; word < 8; ++word)
      all &= used[word] == ~0u;
    g.bytes = all ? kFloatConstantsUboBytes
          : g.groups ? (64u - u32(std::countr_zero(g.groups))) * u32(kConstantGroupBytes)  // last group + 1
                     : 16u;
    g.used = used;
  }
  return g;
}

// The registers of a group the shader reads, bit i = the group's register i.
u32 GroupRegisters(const u32 used[8], u32 group) {
  return (used[group / 8] >> (group % 8 * 4)) & 0xFu;
}

// The registers a shader reads ('used', ShaderCacheEntry::floatConstants) as a
// little-endian upload of all 256, reusing the last upload on this command list
// when it holds them with the same bytes. Only the groups holding a register
// the shader reads are written, whole: fixed-size copies the compiler keeps
// inline, where a run of registers at a time cost a branch per register.
UploadAllocation UploadFloatConstants(const FloatConstants &constants, const u32 used[8],
                                      ConstantUpload &last, const ShaderCacheEntry *entry) {
  // banjo-nx (banjo_gpu_literals_cbuf): the shader's literal registers it reads from the constant buffer hold its
  // literal values, as the console's Direct3D loads them at SetShader. An upload holding another shader's (or none) is
  // not reused for it.
  const ShaderCacheEntry *literals = entry && entry->literalCount ? entry : nullptr;
  bool reuse = bool(last.alloc) && (!literals || last.literals == literals);
  for (u32 word = 0; reuse && word < 8; ++word)
    reuse = !(used[word] & ~last.valid[word]);
  // Within the replay that last matched 'last', only groups written since can
  // differ (the running device is the same throughout a replay).
  const bool tracked = constants.replay && last.replay == constants.replay;
  const uint64_t dirty = tracked ? *constants.dirty : ~uint64_t(0);
  const GroupSummary &summary = SummaryOf(used);  // banjo-nx (2026-10-19, render-thread proposal 12)
  const uint64_t groups = summary.groups;
  // Only the registers the shader reads count: the rest of a group may be
  // another shader's, and differ.
  for (uint64_t check = reuse ? groups & dirty : 0; reuse && check; check &= check - 1) {
    const u32 group = 63 - u32(std::countr_zero(check));
    const u32 registers = GroupRegisters(used, group);
    const u8 *cached = last.bytes + group * kConstantGroupBytes;
    const u8 *guest = constants.Register(group * 4);
    uint64_t diff = 0;
    for (u32 i = 0; i < 4; ++i) {
      if (!((registers >> i) & 1))
        continue;
      uint64_t a[2], b[2];
      std::memcpy(a, cached + i * 16, 16);
      std::memcpy(b, guest + i * 16, 16);
      diff |= (a[0] ^ b[0]) | (a[1] ^ b[1]);
    }
    reuse = diff == 0;
  }
  if (reuse) {
    if (constants.replay && !tracked) {
      // Every register the draw reads now matches: keep just those, and
      // track the replay's writes from here.
      std::memcpy(last.valid, used, sizeof(last.valid));
      last.replay = constants.replay;
      *constants.dirty = 0;
    }
    return last.alloc;
  }

  // banjo-nx (2026-10-19, render-thread proposal 10): only the bytes the shader reads (its groups, its literal
  // registers; all of them when it indexes) are allocated, so only those are cleaned at the submit; the uniform buffer
  // stays bound at its full size, which the allocation keeps room for in the chunk. The registers past what is
  // allocated are never read by this shader (it reads only those in floatConstants, all of them when it indexes).
  uint32_t need = summary.bytes;
  if (literals) {
    for (u32 i = 0; i < literals->literalCount; ++i) {
      const ShaderLiteral &l = g_shaderLiterals[literals->literalOffset + i];
      if (l.reg < 256)
        need = std::max(need, (l.reg + 1) * 16u);
    }
  }
  UploadAllocation alloc = Video::UploadsLocked().AllocateWithRoom(need, kFloatConstantsUboBytes, 256);
  if (!alloc)
    return alloc;
  auto *out = static_cast<u8 *>(alloc.cpu);
  // banjo-nx (2026-10-18): register 256, zero (pass bonerow of tools/deko3d_glsl_opt.py), for a shader that indexes.
  if (need > 256 * 16)
    std::memset(out + 256 * 16, 0, kFloatConstantsUboBytes - 256 * 16);
  // The upload memory is write-combined: written in order, never read.
  for (uint64_t remaining = groups; remaining;) {
    const u32 group = u32(std::countl_zero(remaining));
    remaining &= ~(uint64_t(1) << (63 - group));
    u32 lanes[kConstantGroupBytes / 4];
    std::memcpy(lanes, constants.Register(group * 4), kConstantGroupBytes);
    std::memcpy(last.bytes + group * kConstantGroupBytes, lanes, kConstantGroupBytes);
    for (u32 &lane : lanes)
      lane = std::byteswap(lane);
    std::memcpy(out + group * kConstantGroupBytes, lanes, kConstantGroupBytes);
  }
  // Every register of those groups is in the upload, with the bytes it has
  // now.
  std::memcpy(last.valid, summary.valid, sizeof(last.valid));
  // banjo-nx (banjo_gpu_literals_cbuf): the literal registers, after the groups (a group may hold one). They are not
  // the device's values: out of 'valid', so a shader reading them as registers takes a new upload.
  last.literals = literals;
  if (literals) {
    for (u32 i = 0; i < literals->literalCount; ++i) {
      const ShaderLiteral &l = g_shaderLiterals[literals->literalOffset + i];
      if (l.reg >= 256)
        continue;
      std::memcpy(out + l.reg * 16, l.value, 16);
      last.valid[l.reg / 32] &= ~(1u << (l.reg % 32));
    }
  }
  last.alloc = alloc;
  last.replay = constants.replay;
  if (constants.replay)
    *constants.dirty = 0;
  return alloc;
}

// ---------------------------------------------------------------------------
// Pushed constants (banjo-nx, 2026-10-19, banjo_deko3d_push_constants; render-thread proposals 2 and 5)
// ---------------------------------------------------------------------------
// On deko3d the vertex shader's float constants, the pixel shader's and SharedConstants live in three fixed uniform
// buffers (zeroed once, so register 256 stays zero), bound at the bindings the game shaders read (0, 1, 2) and updated
// with pipelined constant-buffer updates (plume::Deko3DPushUniform: dkCmdBufPushConstants; a draw reads the values
// pushed before it in command order). ConstantUpload is then a model of what the GPU's buffer holds after the list's
// updates so far (valid: registers holding the device's bytes in 'bytes'; literal_regs: registers holding 'literals''s
// literal values), reset with each list (Bound). A draw pushes each 64-byte group holding a register the shader reads
// that is not valid or whose guest bytes differ; within a command buffer replay, a valid group the replay has not
// written since (its dirty mask) needs no compare. Then the shader's literal registers, unless they hold them already.
// Every register a shader reads holds what UploadFloatConstants would have written: the device's bytes, byte-swapped,
// or the literal. SharedConstants: the 64-byte lines that differ from what the buffer holds; plume reads bound
// textures from the renderer's copy (Deko3DSetSharedWords). Draws whose point_sprite_gs reads SharedConstants through
// its address keep the ring uploads (an update is ordered for constant-bank reads, not for memory reads).
#if defined(PLUME_DEKO3D)
struct PushedBuffers {
  std::unique_ptr<plume::RenderBuffer> buffer;
  uint64_t address = 0;
};
PushedBuffers g_pushed_buffers;
constexpr uint64_t kPushedFloatStride = (kFloatConstantsUboBytes + 255u) & ~uint64_t(255);
constexpr uint64_t kPushedSharedOffset = 2 * kPushedFloatStride;

bool EnsurePushedBuffers() {
  if (g_pushed_buffers.address)
    return true;
  auto &s = State();
  const uint64_t size = kPushedSharedOffset + ((sizeof(SharedConstants) + 255u) & ~uint64_t(255));
  g_pushed_buffers.buffer = s.device->createBuffer(plume::RenderBufferDesc::UploadBuffer(size));
  if (!g_pushed_buffers.buffer)
    return false;
  if (void *cpu = g_pushed_buffers.buffer->map()) {
    std::memset(cpu, 0, size);  // register 256 (and everything not pushed yet) zero
    g_pushed_buffers.buffer->unmap();
  }
  g_pushed_buffers.address = g_pushed_buffers.buffer->getDeviceAddress();
  return g_pushed_buffers.address != 0;
}

// The registers of the groups in a byte of a group mask (group word * 8 + k at bit 7 - k, as SummaryOf takes them),
// as a 'valid' word.
constexpr std::array<u32, 256> kGroupByteRegisters = [] {
  std::array<u32, 256> t{};
  for (u32 b = 0; b < 256; ++b) {
    for (u32 k = 0; k < 8; ++k) {
      if ((b >> (7 - k)) & 1)
        t[b] |= 0xFu << (k * 4);
    }
  }
  return t;
}();

// One stage's float constants (see above); 'ubo' its buffer's address.
// wwe2k14 (2026-11-15, wwe2k14_draw_merge): 'push_out', when given, gets the groups pushed (bit 63 - group).
void PushFloatConstants(plume::RenderCommandList *cmd, const FloatConstants &constants, const u32 used[8],
                        ConstantUpload &last, const ShaderCacheEntry *entry, uint64_t ubo,
                        uint64_t *push_out = nullptr) {
  const GroupSummary &summary = SummaryOf(used);
  const ShaderCacheEntry *literals = entry && entry->literalCount ? entry : nullptr;
  // The shader's literal registers, when the buffer holds them (literal_regs is exactly one shader's): a shader that
  // indexes reads every register, its literal ones included, and those hold the literal, not the device's bytes.
  const u32 *own_literals = literals && last.literals == literals ? last.literal_regs : nullptr;
  const bool tracked = constants.replay && last.replay == constants.replay;
  const uint64_t dirty = tracked ? *constants.dirty : ~uint64_t(0);
  // The groups to update (bit 63 - group, as UsedGroups).
  uint64_t push = 0;
  // sa2-nx (2026-10-20, sa2_renut_snapshot_deltas_constants): within a tracked replay (the chain's draws are one) with
  // none of the shader's groups dirty, a group is pushed only for a register the buffer does not hold: when every
  // register the shader reads (but its own literal ones) is held, the loop below would push nothing. Word by word.
  bool all_held = tracked && (dirty & summary.groups) == 0;
  for (u32 w = 0; all_held && w < 8; ++w)
    all_held = (used[w] & ~(own_literals ? own_literals[w] : 0u) & ~last.valid[w]) == 0;
  for (uint64_t check = all_held ? 0 : summary.groups; check; check &= check - 1) {
    const u32 bit = u32(std::countr_zero(check));
    const u32 group = 63 - bit;
    const u32 lits = own_literals ? (own_literals[group / 8] >> (group % 8 * 4)) & 0xFu : 0u;
    const u32 registers = GroupRegisters(used, group) & ~lits;
    const u32 held = (last.valid[group / 8] >> (group % 8 * 4)) & 0xFu;
    if (registers & ~held) {
      push |= uint64_t(1) << bit;
      continue;
    }
    if (!((dirty >> bit) & 1))
      continue;  // valid, and the replay has not written it since
    const u8 *cached = last.bytes + group * kConstantGroupBytes;
    const u8 *guest = constants.Register(group * 4);
    uint64_t diff = 0;
    for (u32 i = 0; i < 4; ++i) {
      if (!((registers >> i) & 1))
        continue;
      uint64_t a[2], b[2];
      std::memcpy(a, cached + i * 16, 16);
      std::memcpy(b, guest + i * 16, 16);
      diff |= (a[0] ^ b[0]) | (a[1] ^ b[1]);
    }
    if (diff)
      push |= uint64_t(1) << bit;
  }
  if (push_out)
    *push_out = push;
  // The updates, a run of consecutive groups at a time.
  uint64_t pushed_bytes = 0;
  bool overwrote_literal = false;
  for (uint64_t remaining = push; remaining;) {
    const u32 first = u32(std::countl_zero(remaining));  // the lowest group left
    u32 count = 0;
    while (first + count < 64 && ((remaining >> (63 - (first + count))) & 1))
      ++count;
    alignas(16) u32 lanes[64 * kConstantGroupBytes / 4];
    for (u32 k = 0; k < count; ++k) {
      const u32 group = first + k;
      const u8 *guest = constants.Register(group * 4);
      std::memcpy(last.bytes + group * kConstantGroupBytes, guest, kConstantGroupBytes);
      std::memcpy(lanes + k * (kConstantGroupBytes / 4), guest, kConstantGroupBytes);
      last.valid[group / 8] |= 0xFu << (group % 8 * 4);
      const u32 lits = (last.literal_regs[group / 8] >> (group % 8 * 4)) & 0xFu;
      if (lits) {
        overwrote_literal = true;
        last.literal_regs[group / 8] &= ~(0xFu << (group % 8 * 4));
      }
      remaining &= ~(uint64_t(1) << (63 - group));
    }
    for (u32 k = 0; k < count * (kConstantGroupBytes / 4); ++k)
      lanes[k] = std::byteswap(lanes[k]);
    plume::Deko3DPushUniform(cmd, ubo, kFloatConstantsUboBytes, first * kConstantGroupBytes, lanes,
                             count * kConstantGroupBytes);
    pushed_bytes += count * kConstantGroupBytes;
  }
  // The literal registers: after the groups (a group may hold one, and its update overwrote it).
  if (overwrote_literal && last.literals != literals)
    last.literals = nullptr;  // another shader's literals, no longer all in place
  if (literals && (last.literals != literals || overwrote_literal)) {
    if (last.literals != literals) {
      // Another shader's literal registers left in the buffer are out of 'valid' already; literal_regs is this one's.
      for (u32 &word : last.literal_regs)
        word = 0;
    }
    for (u32 i = 0; i < literals->literalCount; ++i) {
      const ShaderLiteral &l = g_shaderLiterals[literals->literalOffset + i];
      if (l.reg >= 256)
        continue;
      plume::Deko3DPushUniform(cmd, ubo, kFloatConstantsUboBytes, l.reg * 16, l.value, 16);
      pushed_bytes += 16;
      last.valid[l.reg / 32] &= ~(1u << (l.reg % 32));
      last.literal_regs[l.reg / 32] |= 1u << (l.reg % 32);
    }
    last.literals = literals;
  }
  // The replay's writes from here: the next draw of this replay skips a valid group the replay has not written since,
  // so 'valid' keeps only registers that hold the device's bytes now: those of the groups pushed, those this draw
  // compared, and (tracked) those of groups the replay has not written since this replay's last draw. A register of a
  // group compared for another (a shader reads some of a group's registers) is not known (emulator verify run 61: 8 %
  // of the draws read one stale).
  if (constants.replay) {
    const uint64_t unsure = (tracked ? dirty : ~uint64_t(0)) & ~push;
    // sa2-nx (2026-10-20): with no group unsure (a chain draw whose groups are all clean) the loop changes nothing.
    for (u32 word = 0; unsure && word < 8; ++word)
      last.valid[word] &= ~kGroupByteRegisters[u32(unsure >> (56 - word * 8)) & 0xFFu] | used[word];
    last.replay = constants.replay;
    *constants.dirty = 0;
  } else {
    last.replay = 0;
  }
  banjo::renut_gpu::CountPushedConstants(pushed_bytes, 0);
  if (banjo::renut_gpu::PushConstantsVerifyOn()) {
    bool ok = true;
    const u32 *literal_regs = literals && last.literals == literals ? last.literal_regs : nullptr;
    for (u32 r = 0; r < 256 && ok; ++r) {
      if (!((used[r / 32] >> (r % 32)) & 1))
        continue;
      if (literal_regs && ((literal_regs[r / 32] >> (r % 32)) & 1))
        continue;  // the literal (checked below)
      ok = ((last.valid[r / 32] >> (r % 32)) & 1) &&
           std::memcmp(last.bytes + r * 16, constants.Register(r), 16) == 0;
    }
    if (literals) {
      for (u32 i = 0; i < literals->literalCount && ok; ++i) {
        const u32 reg = g_shaderLiterals[literals->literalOffset + i].reg;
        ok = reg >= 256 || (last.literals == literals && ((last.literal_regs[reg / 32] >> (reg % 32)) & 1));
      }
    }
    if (!ok) {
      static uint32_t logged = 0;
      if (logged++ < 16)
        RGPU_WARN("[pushed] a register the shader reads is not what the model says the GPU holds (banjo_deko3d_push_"
                  "constants_verify)");
      banjo::renut_gpu::CountPushedConstants(1, 3);
    }
  }
}

// SharedConstants: the lines that differ from what the buffer holds.
// sa2-nx (2026-10-20, sa2_renut_inline_line_compare): whether a line of the shared constants differs from the held
// one: a whole 64-byte line as fixed-size loads the compiler keeps inline (a memcmp call per line before: 21 calls a
// draw, the render thread's memcmp of the first console profile); the 16-byte tail by memcmp.
inline bool SharedLineDiffers(const u8 *a, const u8 *b, u32 n) {
  static const bool inline_on = REXCVAR_GET(sa2_renut_inline_line_compare);
  static const bool neon = REXCVAR_GET(sa2_renut_neon_compare);  // sa2-nx (2026-10-20): sa2_line_compare.h
  if (n != 64 || !inline_on)
    return std::memcmp(a, b, n) != 0;
  return sa2::renut::Line64Differs(a, b, neon);
}

// wwe2k14 (2026-11-15, wwe2k14_run_fast): the keys PushSharedConstants and DrawStateLocked's run lines read at every
// draw, latched once into plain bools. A function's static const is a guard load (an acquire) at every call: the line
// compare above made two a compared line, the hottest part of PushSharedConstants in console80's profile (38 of its
// 48 render-thread samples on heavy frames at the compare loop). Read and latched only under State().mutex.
struct RunKeys {
  bool ready = false;
  bool run_fast = false, inline_on = false, neon = false;
  uint32_t verify_first = 0, verify_every = 0;
  // wwe2k14 (2026-11-15, wwe2k14_run_early): the early run path and its verify (DrawStateLocked).
  bool run_early = false;
  uint32_t early_first = 0, early_every = 0;
  // wwe2k14 (2026-11-15, wwe2k14_run_emit): the run emitter (requires run_early) and its verify (DrawStateLocked).
  bool run_emit = false;
  uint32_t emit_first = 0, emit_every = 0;
  // wwe2k14 (2026-11-15, wwe2k14_draw_merge): the merge (counted on deko3d with the pushed constants; taken only with
  // run_emit), its verify by runs, its run cap and its A/B frames per phase.
  bool draw_merge = false;
  uint32_t merge_first = 0, merge_every = 0, merge_max = 0, merge_ab = 0;
};
RunKeys g_run_keys;
[[gnu::noinline]] void LatchRunKeys() {
  RunKeys k;
  k.run_fast = REXCVAR_GET(wwe2k14_run_fast);
  k.inline_on = REXCVAR_GET(sa2_renut_inline_line_compare);
  k.neon = REXCVAR_GET(sa2_renut_neon_compare);
  k.verify_first = uint32_t(std::max(REXCVAR_GET(wwe2k14_run_fast_verify), 0));
  k.verify_every = uint32_t(std::max(REXCVAR_GET(wwe2k14_run_fast_verify_every), 0));
  k.run_early = k.run_fast && REXCVAR_GET(wwe2k14_run_early);
  k.early_first = uint32_t(std::max(REXCVAR_GET(wwe2k14_run_early_verify), 0));
  k.early_every = uint32_t(std::max(REXCVAR_GET(wwe2k14_run_early_verify_every), 0));
  k.run_emit = k.run_early && REXCVAR_GET(wwe2k14_run_emit);
  k.emit_first = uint32_t(std::max(REXCVAR_GET(wwe2k14_run_emit_verify), 0));
  k.emit_every = uint32_t(std::max(REXCVAR_GET(wwe2k14_run_emit_verify_every), 0));
  k.draw_merge = REXCVAR_GET(wwe2k14_draw_merge);
  k.merge_first = uint32_t(std::max(REXCVAR_GET(wwe2k14_draw_merge_verify), 0));
  k.merge_every = uint32_t(std::max(REXCVAR_GET(wwe2k14_draw_merge_verify_every), 0));
  k.merge_max = uint32_t(std::max(REXCVAR_GET(wwe2k14_draw_merge_max), 0));
  k.merge_ab = uint32_t(std::max(REXCVAR_GET(wwe2k14_draw_merge_ab), 0));
  k.ready = true;
  g_run_keys = k;
}
inline const RunKeys &RunKeysLocked() {
  if (!g_run_keys.ready) [[unlikely]]
    LatchRunKeys();
  return g_run_keys;
}

// wwe2k14 (2026-11-15, wwe2k14_run_fast): what the last push's draw left in the shared constants' lines 8, 15 and
// 17-21 depends on beyond the device chunks, targets and viewport the run test checks (DrawStateLocked): 'clean' when
// it wrote there only what a draw without fetches, memexport, points or tessellation writes (zeros, and the values
// the render state, targets and viewport give), whether it kept a pixel shader (the alpha test words), its memexport
// buffer (the address word) and the A/B half.
struct RunPush {
  bool clean = false;
  bool ps = false;
  const void *memexport = nullptr;
  int ab_off = 0;
};
RunPush g_run_push;
bool g_run_disabled = false;  // a verify found a difference: the run lines are off for the rest of the run
uint64_t g_run_draws = 0;     // run draws so far (the verify's first N and every Kth count them)
// Lines 8 (booleans, screen offset and scale, alpha test, fetch data address), 15 (memexport address, screen space,
// fetch data size, memexport windows 0-2) and 17-21 (bound fetches 2-15, point state, viewport size, resolution scale,
// FLT_MAX, pixel origin, padding). Line 16 (memexport window 3, tessellation with the first vertex, bound fetches 0-1)
// changes at nearly every draw and is always compared.
constexpr u32 kRunLines = (1u << 8) | (1u << 15) | (0x1Fu << 17);
// The counts for the 10 s line (ChainReuseReport): written by the render thread alone (load + store, no atomic
// read-modify-write at each draw), read as running totals by the report.
enum RunFastCount : u32 { kRunHit, kRunMiss, kRunMissPush, kRunMissKind, kRunMissChunks, kRunMissTargetsNew,
                          kRunMissViewport, kRunVerified, kRunDifferences, kRunCounts };
std::atomic<uint64_t> g_run_counts[kRunCounts];
inline void RunCount(u32 i) {
  g_run_counts[i].store(g_run_counts[i].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
// wwe2k14 (2026-11-15, wwe2k14_run_early): the chain draw whose push was the last one and that push's count (they were
// statics of DrawStateLocked's push block; the early test at the top of the draw reads them too).
uint64_t g_texture_push_seq = 0, g_texture_push_count = 0;

// sa2-nx (2026-10-20, sa2_renut_chain_reuse): the pushes counted; 'equal_lines' (bit i = 64-byte line i) are lines the
// buffer holds already: the texture words of a chain draw that are the previous draw's when it pushed last, and the
// vertex fetch slots a draw without fetches leaves zero when the last push's were zero too.
uint64_t g_shared_pushes = 0;
bool g_held_fetch_slots_zero = false;  // the buffer's vertex fetch slots (lines 9-14) are zero
constexpr u32 kTextureLines = 0xFFu;      // lines 0-7: the texture and sampler words
constexpr u32 kFetchSlotLines = 0x7E00u;  // lines 9-14: vertex_fetch_slots
static_assert(offsetof(SharedConstants, vertex_fetch_slots) == 9 * 64 &&
              sizeof(SharedConstants::vertex_fetch_slots) == 6 * 64);

void PushSharedConstants(plume::RenderCommandList *cmd, const SharedConstants &sc, u32 equal_lines = 0) {
  constexpr u32 kLine = 64;
  constexpr u32 kSize = u32(sizeof(SharedConstants));
  ++g_shared_pushes;
  const uint64_t ubo = g_pushed_buffers.address + kPushedSharedOffset;
  const u8 *now = reinterpret_cast<const u8 *>(&sc);
  u8 *held = reinterpret_cast<u8 *>(&g_bound.pushed_shared);
  uint64_t pushed_bytes = 0;
  if (!g_bound.pushed_shared_valid) {
    plume::Deko3DPushUniform(cmd, ubo, kSize, 0, now, kSize);
    std::memcpy(held, now, kSize);
    g_bound.pushed_shared_valid = true;
    pushed_bytes = kSize;
  } else if (const RunKeys &rk = RunKeysLocked(); rk.run_fast) {
    // wwe2k14 (2026-11-15, wwe2k14_run_fast): first which lines differ (bit i: line i), in one pass with the compare
    // keys latched, then each run of consecutive differing lines pushed. Exact: the set is the loop's below (a line
    // outside 'equal_lines' whose bytes differ from the held ones; the compares read 'held' before any of it is
    // written, as the loop's do, since a run's copy touches only its own lines), and the runs are the same maximal
    // runs of consecutive lines in the same order: the same updates, and 'held' ends the same.
    constexpr u32 kLines = (kSize + kLine - 1) / kLine;
    static_assert(kLines <= 31);
    u32 differ = 0;
    for (u32 i = 0; i < kLines; ++i) {
      if ((equal_lines >> i) & 1u)
        continue;
      const u32 at = i * kLine;
      const u32 n = std::min(kLine, kSize - at);
      const bool d = (n == kLine && rk.inline_on) ? sa2::renut::Line64Differs(held + at, now + at, rk.neon)
                                                  : std::memcmp(held + at, now + at, n) != 0;
      differ |= u32(d) << i;
    }
    while (differ) {
      const u32 first = u32(std::countr_zero(differ));
      const u32 count = u32(std::countr_one(differ >> first));
      const u32 at = first * kLine;
      const u32 end = std::min((first + count) * kLine, kSize);
      plume::Deko3DPushUniform(cmd, ubo, kSize, at, now + at, end - at);
      std::memcpy(held + at, now + at, end - at);
      pushed_bytes += end - at;
      differ &= ~(((1u << count) - 1u) << first);
    }
  } else {
    for (u32 at = 0; at < kSize;) {
      const u32 n = std::min(kLine, kSize - at);
      if (((equal_lines >> (at / kLine)) & 1u) || !SharedLineDiffers(held + at, now + at, n)) {
        at += n;
        continue;
      }
      // A run of lines that differ.
      u32 end = at + n;
      while (end < kSize) {
        const u32 m = std::min(kLine, kSize - end);
        if (((equal_lines >> (end / kLine)) & 1u) || !SharedLineDiffers(held + end, now + end, m))
          break;
        end += m;
      }
      plume::Deko3DPushUniform(cmd, ubo, kSize, at, now + at, end - at);
      std::memcpy(held + at, now + at, end - at);
      pushed_bytes += end - at;
      at = end;
    }
  }
  banjo::renut_gpu::CountPushedConstants(pushed_bytes, 1);
}
#endif  // PLUME_DEKO3D

TextureFetch DeviceTextureFetch(const d3d::Device &dev, u32 r) {
  return TextureFetch::FromGuest(dev.m_Constants.TextureFetch[r]);
}

// banjo-nx (deko3d renderer, docs/deko3d-renderer.md): the sampler words hold the sampler id where a texture handle has
// it (bit 20 up), so the deko3d shaders make the handle as (texture word & 0xFFFFF) | (sampler word & 0xFFF00000): no
// shift, and the form Ryujinx's shader translator follows back to the constant buffer (the emulator tests).
inline u32 SamplerWord(u32 slot) { return IsDeko3D() ? slot << 20 : slot; }

// banjo-nx (2026-10-19, CPU proposal 2, banjo_renut_cpu_memos): FillTextures' answer per fetch slot (the shared-constant
// index and sampler words), keyed by the texture address, the device's fetch constant and the guest header's words,
// valid for the frame (the first bind of a frame runs the content check) while g_texture_epoch is unchanged. A hit does
// the bind's transitions and counters again.
struct TextureSlotMemo {
  u32 va = 0;
  u32 device[6] = {};
  u32 header[6] = {};
  uint64_t frame = 0;
  uint64_t epoch = 0;
  uint64_t depth_epoch = 0;  // banjo-nx (2026-10-19, render-thread proposal 3): for binds through depth words
  u32 dim = 0;
  u32 index = 0;
  u32 sampler = 0;
  BindEffects fx;
};
// banjo-nx (2026-10-19, render-thread proposal 3): by texture (its header address and the fetch constant's first
// words), not by fetch slot: a texture bound earlier in the frame, through any slot, is a hit.
constexpr uint32_t kTextureMemoEntries = 512;
TextureSlotMemo g_texture_slot_memo[kTextureMemoEntries];

// sa2-nx (2026-10-20, sa2_renut_chain_reuse): 'slot_fx' (32 entries, or null) receives each bound slot's effects (its
// memo entry's on a hit, the bind's otherwise) and 'all_memo' whether every bound slot went through the memo (a
// texture header to key it), for the chain's reuse of the next draw.
// WWE 2K14: the game draws with fetch constants whose type bits are 0 and no texture in the device's slot (the crowd's
// light map in the crowd atlas, the blur and shadow passes). The base address and format stay in the constant, and the
// console's GPU samples them (the emulated path needs gpu_allow_invalid_fetch_constants for the same reason). Renut
// binds by header, so here the base page finds the header last bound or resolved to at that address.
std::unordered_map<u32, u32> g_wwe_header_by_base;

// wwe2k14 (2026-11-11): wwe2k14_reuse_bytes, wwe2k14_reuse_stats, wwe2k14_header_by_base_memo and
// wwe2k14_fetch_alloc_skip, latched once into plain bools (as backend/queued.cpp's QueuedKeys: no static's guard at
// each draw). Read and latched only under State().mutex (FillTextures, DrawStateLocked, ResolveStateLocked); the keys
// are init-only.
struct ReuseKeys {
  bool ready = false;
  bool bytes = false, stats = false, header_memo = false, fetch_skip = false;
  // wwe2k14 (2026-11-15, render-thread CPU): DrawStateLocked's other per-draw keys, which were function statics (a
  // guard load, an acquire, at each draw for each: console80's heavy-frame profile has 10 render-thread samples on
  // the two diagnostic dumps' guards alone). Same values, read once.
  bool bind_log = false, const_dump = false, chain_reuse = false, chain_verify = false, partial_clear = false;
  bool fetch_data_unread = false, fetch_slots_skip = false, draw_run = false, draw_log = false;
  uint64_t stream_dump_vs = 0;  // banjo_renut_diag_stream_dump_vs, parsed (0: off)
};
ReuseKeys g_reuse_keys;
[[gnu::noinline]] void LatchReuseKeys() {
  ReuseKeys k;
  k.bind_log = REXCVAR_GET(wwe2k14_bind_log) > 0;
  k.const_dump = !std::string(REXCVAR_GET(wwe2k14_const_dump_ps)).empty();
  k.chain_reuse = REXCVAR_GET(sa2_renut_chain_reuse);
  k.chain_verify = k.chain_reuse && REXCVAR_GET(sa2_renut_chain_reuse_verify);
  k.partial_clear = REXCVAR_GET(sa2_renut_shared_partial_clear);
  k.fetch_data_unread = REXCVAR_GET(sa2_renut_fetch_data_unread);
  k.fetch_slots_skip = REXCVAR_GET(sa2_renut_fetch_slots_skip);
  k.draw_run = k.chain_reuse && REXCVAR_GET(wwe2k14_draw_run);
  k.draw_log = !REXCVAR_GET(sa2_renut_lean_diagnostics) || REXCVAR_GET(banjo_renut_diag_draw_log_s) > 0;
  {
    const std::string v = REXCVAR_GET(banjo_renut_diag_stream_dump_vs);
    k.stream_dump_vs = v.empty() ? 0ull : uint64_t(std::strtoull(v.c_str(), nullptr, 16));
  }
  k.bytes = REXCVAR_GET(wwe2k14_reuse_bytes);
  k.stats = REXCVAR_GET(wwe2k14_reuse_stats);
  k.header_memo = REXCVAR_GET(wwe2k14_header_by_base_memo);
  k.fetch_skip = REXCVAR_GET(wwe2k14_fetch_alloc_skip) && REXCVAR_GET(sa2_renut_fetch_data_unread);
  k.ready = true;
  g_reuse_keys = k;
}
inline const ReuseKeys &ReuseKeysLocked() {
  if (!g_reuse_keys.ready) [[unlikely]]
    LatchReuseKeys();
  return g_reuse_keys;
}

// wwe2k14 (2026-11-11, wwe2k14_reuse_stats): the chain draws' reuse of the previous draw's derived state, by path:
// hits, misses, and the hits only the byte tests found (wwe2k14_reuse_bytes: a chunk they read changed). Counted on the
// render thread, read and cleared by the 10 s report on the game thread (ChainReuseReport).
enum ReusePath : u32 { kReuseTargets, kReuseTextures, kReuseViewport, kReuseKey, kReusePipeline, kReusePaths };
std::atomic<uint64_t> g_reuse_counts[kReusePaths][3];
// wwe2k14 (2026-11-14, wwe2k14_draw_run): chain draws whose key test ran with the run test on: [0] reused with no chunk
// changed, [1] reused only by the byte compare (the draw run's hits), [2] not reused. Printed on the 10 s line whenever
// wwe2k14_draw_run is on, independent of wwe2k14_reuse_stats. [3..8]: the misses by their first failing test (seq break,
// key bytes differ, shaders, declaration/primitive/instancing/alpha test, targets/surface epoch, A/B half).
enum DrawRunMiss : u32 { kRunMissSeq, kRunMissState, kRunMissShader, kRunMissLayout, kRunMissTargets, kRunMissAb,
                         kRunMisses };
std::atomic<uint64_t> g_draw_run_counts[3 + kRunMisses];
void CountReuse(u32 path, bool hit, bool by_bytes = false) {
  g_reuse_counts[path][hit ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
  if (by_bytes)
    g_reuse_counts[path][2].fetch_add(1, std::memory_order_relaxed);
}

// wwe2k14 (2026-11-11, wwe2k14_header_by_base_memo): g_wwe_header_by_base[base] = va, written only when it changes.
// The mirror holds, per entry (by the page's low 8 bits), the last base and header written through here; both writers
// (FillTextures, ResolveStateLocked) come here and nothing erases from the map, so a mirror entry that matches is the
// map's value. 'va' is never 0 (the callers' test), so an empty entry never matches.
struct HeaderByBaseMemo {
  u32 base = 0, va = 0;
};
HeaderByBaseMemo g_header_by_base_memo[256];
void NoteHeaderByBase(u32 base, u32 va) {
  if (ReuseKeysLocked().header_memo) {
    HeaderByBaseMemo &m = g_header_by_base_memo[base & 255];
    if (m.va == va && m.base == base)
      return;
    g_wwe_header_by_base[base] = va;
    m.base = base;
    m.va = va;
    return;
  }
  g_wwe_header_by_base[base] = va;
}

void FillTextures(const GuestDevice &device, u32 fetch_mask, SharedConstants &sc, BindEffects *slot_fx = nullptr,
                  bool *all_memo = nullptr) {
  if (all_memo)
    *all_memo = banjo::renut_gpu::CpuMemosOn();
  // sa2-nx (2026-10-20, sa2_renut_texture_defaults_copy): the null words as one copy of a block made once (160 stores a
  // draw before).
  struct DefaultWords {
    u32 indices[3][32];
    u32 samplers[32];
  };
  static const DefaultWords kDefaults = [] {
    DefaultWords w{};
    for (u32 r = 0; r < 32; ++r) {
      w.indices[0][r] = kNullTextureSlot;
      w.indices[1][r] = kNullTexture3DSlot;
      w.indices[2][r] = kNullTextureCubeSlot;
      w.samplers[r] = SamplerWord(kLinearClampSamplerSlot);
    }
    return w;
  }();
  static const bool defaults_copy = REXCVAR_GET(sa2_renut_texture_defaults_copy);
  if (defaults_copy) {
    std::memcpy(sc.texture_indices, kDefaults.indices, sizeof(sc.texture_indices));
    std::memcpy(sc.sampler_indices, kDefaults.samplers, sizeof(sc.sampler_indices));
  } else {
    for (u32 r = 0; r < 32; ++r) {
      sc.texture_indices[0][r] = kNullTextureSlot;
      sc.texture_indices[1][r] = kNullTexture3DSlot;
      sc.texture_indices[2][r] = kNullTextureCubeSlot;
      sc.sampler_indices[r] = SamplerWord(kLinearClampSamplerSlot);
    }
  }
  const d3d::Device &dev = device.dev();
  for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
    if (!(fetch_mask & (1u << r)))
      continue;
    TextureFetch fetch = DeviceTextureFetch(dev, r);
    u32 texture_va = device.U32(d3d::kDeviceOffsetTextures + r * 4);
    if (texture_va) {
      if (fetch.IsTexture())
        NoteHeaderByBase(fetch.BasePage(), texture_va);  // wwe2k14 (2026-11-11, wwe2k14_header_by_base_memo)
    } else if (!fetch.IsTexture() && fetch.BasePage()) {
      const auto known = g_wwe_header_by_base.find(fetch.BasePage());
      if (known != g_wwe_header_by_base.end()) {
        texture_va = known->second;
        fetch.dword[0] = (fetch.dword[0] & ~3u) | 2u;
        wwe2k14::stats::NoteDropped(wwe2k14::stats::kFetchByBase);
      } else {
        wwe2k14::stats::NoteDropped(wwe2k14::stats::kFetchNoHeader);
      }
    }
    const auto *header = texture_va ? GuestPtr<const d3d::BaseTexture>(texture_va) : nullptr;
    TextureSlotMemo &m =
        g_texture_slot_memo[((texture_va ^ (fetch.dword[0] * 0x85EBCA6Bu) ^ fetch.dword[1]) * 0x9E3779B1u) >> 23];
    const bool memo = banjo::renut_gpu::CpuMemosOn() && header;
    if (all_memo && !memo)
      *all_memo = false;
    if (memo && m.frame == TextureFrameLocked() && m.epoch == g_texture_epoch && m.va == texture_va &&
        (!m.fx.depth_source || m.depth_epoch == g_depth_epoch) &&
        std::memcmp(m.device, fetch.dword, sizeof(m.device)) == 0 &&
        std::memcmp(m.header, &header->Format, sizeof(m.header)) == 0 &&
        !(m.fx.handover_surface && g_handover_targets && g_handover_targets->depth == m.fx.handover_surface)) {
      for (HostTexture *t : m.fx.transition)
        if (t)
          TransitionTextureLocked(t, plume::RenderTextureLayout::SHADER_READ);
      // banjo-nx (2026-10-19, banjo_deko3d_depth_handover): the target image it was sampled through.
      if (m.fx.handover_surface)
        TransitionSurfaceLocked(m.fx.handover_surface, plume::RenderTextureLayout::SHADER_READ);
      if (m.fx.handover_image)
        TransitionDepthImageLocked(*m.fx.handover_image, plume::RenderTextureLayout::SHADER_READ);
      if (m.fx.float_sampled)
        banjo::renut_gpu::CountDepthFloatSampled();
      if (m.fx.words_viewed)
        banjo::renut_gpu::CountDepthWords(true);
      sc.texture_indices[m.dim][r] = m.index;
      sc.sampler_indices[r] = m.sampler;
      if (slot_fx)
        slot_fx[r] = m.fx;
      continue;
    }
    BindEffects fx;
    const TextureBinding binding = BindTextureLocked(texture_va, fetch, &fx);
    LogTextureBindLocked(r, texture_va, fetch, binding.slot, device.U32(d3d::kDeviceOffsetPixelShader));
    if (slot_fx)
      slot_fx[r] = fx;
    const uint32_t dim = binding.dimension == TextureDimension::Tex3D  ? 1
                         : binding.dimension == TextureDimension::Cube ? 2
                                                                       : 0;
    // Stacked textures go through the 3D fetches, flagged (tfetchStacked in
    // shader_common.h), with the fetch constant's filter between layers and
    // its Z address mode.
    u32 index = binding.slot | binding.scale.code << kResolutionScaleShift;
    if (binding.stacked) {
      index |= kStackedTextureBit;
      if (fetch.VolumeMagFilter() != TextureFilter::Point ||
          fetch.VolumeMinFilter() != TextureFilter::Point) {
        index |= kStackedLayerLinearBit;
      }
      if (fetch.Address(2) == TextureAddress::Wrap)
        index |= kStackedLayerWrapBit;
    }
    sc.texture_indices[dim][r] = index;
    sc.sampler_indices[r] = SamplerWord(SamplerSlotLocked(fetch, binding.lod_scale));
    if (memo) {
      m.va = texture_va;
      std::memcpy(m.device, fetch.dword, sizeof(m.device));
      std::memcpy(m.header, &header->Format, sizeof(m.header));
      m.frame = TextureFrameLocked();
      m.epoch = g_texture_epoch;  // after the bind (its own bumps)
      m.depth_epoch = g_depth_epoch;
      m.dim = dim;
      m.index = index;
      m.sampler = sc.sampler_indices[r];
      m.fx = fx;
    }
  }
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

struct Geometry {
  bool indexed = false;
  u32 index_count = 0;
  plume::RenderIndexBufferView index_view;  // indices from first_vertex
  u32 vertex_count = 0;  // non-indexed host draw count
  u32 first_vertex = 0;  // first guest vertex converted
  u32 vertex_range = 0;  // vertices converted per stream
  // Tessellated draws: one instance per patch, the streams per instance.
  u32 instance_count = 1;
  bool per_instance = false;
  // wwe2k14 (2026-11-15, wwe2k14_draw_merge): made without an allocation of this draw (the index cache's copy, or a
  // plain non-indexed range): the same inputs in the same flush interval and frame give the same Geometry again.
  bool reusable = false;
};

// Reads 'count' guest indices into g_indices.
// wwe2k14 (2026-11-06): a strip restart in g_indices (BuildGeometry).
constexpr u32 kRestartIndex = UINT32_MAX;

bool ReadIndices(const u8 *src, u32 count, bool is32, u32 endian) {
  if (!src || count > kMaxDrawIndices)
    return false;
  g_indices.resize(count);
  if (is32) {
    SwapEndian(endian, src, g_indices.data(), size_t(count) * 4);
  } else {
    const bool swap = endian == 1 || endian == 2;
    for (u32 i = 0; i < count; ++i) {
      uint16_t v;
      std::memcpy(&v, src + i * 2, 2);
      g_indices[i] = swap ? uint16_t((v >> 8) | (v << 8)) : v;
    }
  }
  return true;
}

// Rewrites g_indices for fans and quads as triangle lists.
void ExpandIndices(u32 primitive) {
  // banjo-nx (2026-10-19, render-thread proposal 20): a scratch vector kept between draws (swapped with g_indices, so
  // both keep their capacity), not a new one per fan or quad draw.
  static std::vector<u32> out;
  if (primitive == kTriangleFan) {
    const size_t n = g_indices.size() > 2 ? g_indices.size() - 2 : 0;
    out.resize(n * 3);
    for (size_t i = 2, o = 0; i < g_indices.size(); ++i, o += 3) {
      out[o] = g_indices[0];
      out[o + 1] = g_indices[i - 1];
      out[o + 2] = g_indices[i];
    }
    g_indices.swap(out);
  } else if (primitive == kQuadList) {
    const size_t n = g_indices.size() / 4;
    out.resize(n * 6);
    for (size_t i = 0, o = 0; i + 3 < g_indices.size(); i += 4, o += 6) {
      const u32 a = g_indices[i], b = g_indices[i + 1], c = g_indices[i + 2], d = g_indices[i + 3];
      out[o] = a;
      out[o + 1] = b;
      out[o + 2] = c;
      out[o + 3] = a;
      out[o + 4] = c;
      out[o + 5] = d;
    }
    g_indices.swap(out);
  }
}

// Guest index ranges kept across frames, rebased and in the host format, like
// the vertex streams (g_stream_cache): most draws read index buffers the game
// never rewrites. A range that hashes the same in kStableFlushes frames in a
// row gets a persistent copy, which draws use while the range still hashes the
// same, checked like the streams' (CacheCheckDue, off the render thread), and
// a range rewritten kMaxCacheDrops times is never cached again.
struct IndexKey {
  const u8 *src;
  u32 count, primitive, endian;
  bool is32;
  bool operator==(const IndexKey &) const = default;
};
struct IndexKeyHash {
  size_t operator()(const IndexKey &k) const {
    uint64_t h = uint64_t(reinterpret_cast<uintptr_t>(k.src)) * 0x9E3779B97F4A7C15ull;
    h ^= (uint64_t(k.count) << 16 | k.primitive << 3 | k.endian << 1 | u32(k.is32)) +
         0x632BE59BD9B4E019ull + (h << 6) + (h >> 2);
    return size_t(h);
  }
};
struct CachedIndices {
  uint64_t hash = 0;
  u32 stable = 0;  // frames in a row the range hashed the same
  u32 drops = 0;   // copies dropped because the guest range changed
  bool dynamic = false;
  PoolSpan copy;
  u32 bytes = 0, index_count = 0, lo = 0, max_index = 0;
  bool wide = false;
  uint64_t last_used = 0;               // g_stream_cache_frame
  uint64_t checked_frame = UINT64_MAX;  // frame the range was last hashed or checked in
  uint64_t proven_flush = UINT64_MAX;   // banjo-nx: g_flush_serial the copy was last hashed equal in
  uint64_t exact_frame = UINT64_MAX;    // banjo-nx: g_stream_cache_frame of its last exact check (repeat count)
};
using IndexCache = std::unordered_map<IndexKey, CachedIndices, IndexKeyHash>;
IndexCache g_index_cache;
EntryMemo<IndexCache, IndexKeyHash, 11> g_index_memo;  // banjo-nx: 2,048 slots of a key each (proposal 9)

uint64_t HashIndices(const IndexKey &key) {
  return banjo::renut_gpu::ContentHash64(key.src, size_t(key.count) * (key.is32 ? 4 : 2));  // banjo-nx
}

ContentVerifier<IndexKey, HashIndices> g_index_verifier;

void DropCachedIndices(CachedIndices &c) {
  if (!c.copy)
    return;
  g_stream_cache_bytes -= c.bytes;
  g_copy_pool.Free(c.copy);
  c.copy = {};
  c.bytes = 0;
}

// The draw's indices from the cache, if it has a copy of the guest range.
bool CachedIndexDraw(const IndexKey &key, const DrawCall &call, Geometry &g) {
  auto *entry = g_index_memo.Get(g_index_cache, key, false);
  if (!entry || !entry->second.copy)
    return false;
  CachedIndices &c = entry->second;
  c.last_used = g_stream_cache_frame;
  if (banjo::renut_gpu::ExactStreamsOn()) {
    // banjo-nx (2026-10-17): banjo_renut_exact_streams, as for streams. A changed range is dropped and the draw reads
    // it itself (TrackIndices hashes it again).
    if (c.proven_flush != g_flush_serial &&
        CardsProve(key.src, size_t(key.count) * (key.is32 ? 4 : 2), c.proven_flush, c.hash)) {
      c.proven_flush = g_flush_serial;  // banjo-nx: banjo_renut_store_cards
    } else if (c.proven_flush != g_flush_serial) {
      const bool same = ExactHash(key.src, size_t(key.count) * (key.is32 ? 4 : 2)) == c.hash;
      g_card_diag[7] += same && c.proven_flush != UINT64_MAX && banjo::renut_gpu::StoreCardsVerifyOn();
      banjo::renut_gpu::CountExactCheck(uint64_t(key.count) * (key.is32 ? 4 : 2), !same,
                                        c.exact_frame == g_stream_cache_frame);
      c.exact_frame = g_stream_cache_frame;
      if (!same) {
        DropCachedIndices(c);
        c.stable = 0;
        c.checked_frame = UINT64_MAX;
        c.dynamic = ++c.drops >= kMaxCacheDrops;
        return false;
      }
      c.proven_flush = g_flush_serial;
    }
  } else if (CacheCheckDue(c.checked_frame)) {
    c.checked_frame = g_stream_cache_frame;
    g_index_verifier.Submit(key, c.hash);
  }
  g.first_vertex = u32(int64_t(call.base_vertex) + c.lo);
  g.vertex_range = c.max_index + 1;
  g.indexed = true;
  g.index_count = c.index_count;
  g.index_view = plume::RenderIndexBufferView(
      c.copy.Ref(), c.bytes,
      c.wide ? plume::RenderFormat::R32_UINT : plume::RenderFormat::R16_UINT);
  g.reusable = true;  // wwe2k14 (2026-11-15, wwe2k14_draw_merge)
  return true;
}

// After a draw read the range into g_indices: count how long it has held, and
// give a range that has held long enough its persistent copy.
void TrackIndices(const IndexKey &key, u32 lo, u32 max_index) {
  CachedIndices &c = g_index_memo.Get(g_index_cache, key, true)->second;
  c.last_used = g_stream_cache_frame;
  if (c.dynamic || c.copy || c.checked_frame == g_stream_cache_frame)
    return;
  c.checked_frame = g_stream_cache_frame;
  const uint64_t hash = HashIndices(key);
  c.stable = hash == c.hash ? c.stable + 1 : 0;
  c.hash = hash;
  const bool wide = max_index > 0xFFFE;
  const u32 bytes = u32(g_indices.size()) * (wide ? 4 : 2);
  if (c.stable + 1 < kStableFlushes ||
      g_stream_cache_bytes + bytes > banjo::renut_gpu::StreamCacheMaxBytes(kStreamCacheMaxBytes))  // banjo-nx
    return;
  const PoolSpan copy = g_copy_pool.Allocate(bytes);
  if (!copy)
    return;
  if (wide) {
    auto *out = reinterpret_cast<u32 *>(copy.cpu);
    for (size_t i = 0; i < g_indices.size(); ++i)
      out[i] = g_indices[i] == kRestartIndex ? 0xFFFFFFFFu : g_indices[i] - lo;
  } else {
    auto *out = reinterpret_cast<uint16_t *>(copy.cpu);
    for (size_t i = 0; i < g_indices.size(); ++i)
      out[i] = g_indices[i] == kRestartIndex ? uint16_t(0xFFFF) : uint16_t(g_indices[i] - lo);
  }
  c.copy = copy;
  c.bytes = bytes;
  c.index_count = u32(g_indices.size());
  c.lo = lo;
  c.max_index = max_index;
  c.wide = wide;
  g_stream_cache_bytes += bytes;
}

bool PrepareGeometry(const GuestDevice &device, const DrawCall &call, Geometry &g) {
  const bool expand = call.primitive == kTriangleFan || call.primitive == kQuadList;
  static uint32_t rect_logged = 0;
  if (call.primitive == kRectangleList && !State().rectangle_list_gs && LogLimited(rect_logged, 1))
    RGPU_WARN("Rectangle lists are drawn as triangle lists");

  u32 lo = 0, max_index = 0;  // host indices are g_indices - lo, the largest max_index
  IndexKey index_key{};
  bool cacheable_indices = false;
  if (call.indexed) {
    const u8 *src = nullptr;
    bool is32 = false;
    u32 endian = 0;
    if (call.up_indices) {
      is32 = call.up_indices_32;
      endian = is32 ? 2 : 1;
      src = call.up_indices + size_t(call.start_index) * (is32 ? 4 : 2);
    } else {
      const auto *ib = GuestPtr<const d3d::IndexBuffer>(device.U32(d3d::kDeviceOffsetIndexBuffer));
      if (!ib)
        return false;
      const u32 common = ib->resource.Common;
      is32 = (common & d3d::kIndexBufferCommon32Bit) != 0;
      endian = d3d::IndexBufferEndian(common);
      const u8 *base = AddressPtr(ib->Address);
      if (!base)
        return false;
      src = base + size_t(call.start_index) * (is32 ? 4 : 2);
      // Draw*IndexedPrimitiveUP indices are the game's own memory, only valid
      // during the call; these are an index buffer's.
      index_key = IndexKey{src, call.count, call.primitive, endian, is32};
      cacheable_indices = call.count <= kMaxDrawIndices;
      if (cacheable_indices && CachedIndexDraw(index_key, call, g))
        return true;
    }
    if (!ReadIndices(src, call.count, is32, endian))
      return false;
    // wwe2k14 (2026-11-06, glossy fighters): a strip's all-ones index restarts it (the guest's reset index). It stays
    // all-ones in the host indices (kRestartIndex here; the host back ends restart strips at all-ones) and is left out
    // of the range. Rebased like a vertex, it made the indices 32-bit and drew vertex 0xFFFF: WWE 2K14's sky light cube
    // (60 restarted strips) fanned from a zero vertex on deko3d, and lost its triangles on Vulkan.
    if (!expand && (call.primitive == kLineStrip || call.primitive == kTriangleStrip)) {
      const u32 reset = is32 ? 0xFFFFFFFFu : 0xFFFFu;
      for (u32 &index : g_indices)
        if (index == reset)
          index = kRestartIndex;
    }
    if (expand)
      ExpandIndices(call.primitive);
    if (g_indices.empty())
      return false;
    lo = UINT32_MAX;
    u32 hi = 0;
    for (u32 index : g_indices) {
      if (index == kRestartIndex)
        continue;
      lo = std::min(lo, index);
      hi = std::max(hi, index);
    }
    if (lo == UINT32_MAX)
      return false;
    if (hi - lo >= kMaxDrawVertices)
      return false;
    g.first_vertex = u32(int64_t(call.base_vertex) + lo);
    g.vertex_range = hi - lo + 1;
    max_index = hi - lo;
  } else {
    if (!call.count || call.count > kMaxDrawVertices)
      return false;
    g.first_vertex = call.start_vertex;
    g.vertex_range = call.count;
    if (expand) {
      g_indices.resize(call.count);
      for (u32 i = 0; i < call.count; ++i)
        g_indices[i] = i;
      ExpandIndices(call.primitive);
      if (g_indices.empty())
        return false;
      max_index = call.count - 1;
    } else {
      g.vertex_count = call.count;
      g.reusable = true;  // wwe2k14 (2026-11-15, wwe2k14_draw_merge): derived from the call alone
    }
  }

  if (call.indexed || expand) {
    // The host indices are rebased to the range rather than drawn with a base
    // vertex of -lo: D3D12's SV_VertexID leaves the base vertex out (Vulkan's
    // vertex index includes it), and vertex shaders that fetch by address
    // take the guest index from the vertex ID (renutVertexRegisters).
    // 16-bit when every index fits, like the guest's own format mostly is.
    const bool wide = max_index > 0xFFFE;
    const u32 bytes = u32(g_indices.size()) * (wide ? 4 : 2);
    UploadAllocation alloc = Video::UploadsLocked().Allocate(bytes, 16);
    if (!alloc)
      return false;
    if (wide) {
      auto *out = static_cast<u32 *>(alloc.cpu);
      for (size_t i = 0; i < g_indices.size(); ++i)
        out[i] = g_indices[i] == kRestartIndex ? 0xFFFFFFFFu : g_indices[i] - lo;
    } else {
      auto *out = static_cast<uint16_t *>(alloc.cpu);
      for (size_t i = 0; i < g_indices.size(); ++i)
        out[i] = g_indices[i] == kRestartIndex ? uint16_t(0xFFFF) : uint16_t(g_indices[i] - lo);
    }
    g.indexed = true;
    g.index_count = u32(g_indices.size());
    g.index_view = plume::RenderIndexBufferView(
        alloc.ref, bytes, wide ? plume::RenderFormat::R32_UINT : plume::RenderFormat::R16_UINT);
    if (cacheable_indices)
      TrackIndices(index_key, lo, max_index);
  }
  return true;
}

// banjo-nx (banjo_gpu_tess_grid, package 27): the index list of a tessellation grid, made once per kind and level: the
// triangles renutVertexRegisters' kinds 1 and 2 place, in their order, with their corners, each corner as its grid
// vertex's number (kinds 3 and 4 there). Render thread; the buffers live as long as the device.
struct TessellationGrid {
  std::unique_ptr<plume::RenderBuffer> buffer;
  u32 index_count = 0;
  bool wide = false;
};
std::map<u32, TessellationGrid> g_tess_grids;  // key: triangles << 8 | level

const TessellationGrid *TessellationGridFor(bool triangles, u32 level) {
  TessellationGrid &grid = g_tess_grids[(triangles ? 1u : 0u) << 8 | level];
  if (grid.buffer)
    return &grid;
  std::vector<u32> indices;
  if (triangles) {
    auto number = [](u32 a, u32 b) { return a * (a + 1) / 2 + b; };
    for (u32 t = 0; t < level * level; ++t) {
      u32 row = u32(std::sqrt(double(t)));
      while (row * row > t)
        --row;
      while ((row + 1) * (row + 1) <= t)
        ++row;
      const u32 k = t - row * row, b = k / 2;
      if ((k & 1) == 0) {
        indices.insert(indices.end(), {number(row, b), number(row + 1, b), number(row + 1, b + 1)});
      } else {
        indices.insert(indices.end(), {number(row, b), number(row + 1, b + 1), number(row, b + 1)});
      }
    }
  } else {
    auto number = [level](u32 u, u32 v) { return v * (level + 1) + u; };
    for (u32 t = 0; t < 2 * level * level; ++t) {
      const u32 cell = t / 2, u = cell % level, v = cell / level;
      if ((t & 1) == 0)
        indices.insert(indices.end(), {number(u, v), number(u + 1, v), number(u + 1, v + 1)});
      else
        indices.insert(indices.end(), {number(u, v), number(u + 1, v + 1), number(u, v + 1)});
    }
  }
  const u32 points = triangles ? (level + 1) * (level + 2) / 2 : (level + 1) * (level + 1);
  grid.wide = points > 0xFFFF;
  const size_t bytes = indices.size() * (grid.wide ? 4 : 2);
  auto buffer = State().device->createBuffer(
      plume::RenderBufferDesc::UploadBuffer(bytes, plume::RenderBufferFlag::INDEX));
  void *mapped = buffer ? buffer->map() : nullptr;
  if (!mapped)
    return nullptr;
  if (grid.wide) {
    std::memcpy(mapped, indices.data(), bytes);
  } else {
    auto *out = static_cast<uint16_t *>(mapped);
    for (size_t i = 0; i < indices.size(); ++i)
      out[i] = uint16_t(indices[i]);
  }
  buffer->unmap();
  buffer->setName(fmt::format("banjo-nx tessellation grid {} {}", triangles ? "triangles" : "quads", level));
  grid.buffer = std::move(buffer);
  grid.index_count = u32(indices.size());
  return &grid;
}

// Tessellated draws (DrawCall::tessellation): the patches become instances of a
// grid the vertex shader places (renutVertexRegisters in shader_common.h), at
// one level for the whole draw, the highest any patch edge asks for.
bool PrepareTessellation(const GuestDevice &device, const DrawCall &call, Geometry &g,
                         u32 tessellation[4]) {
  const bool triangles = call.primitive == kTrianglePatch;
  if (!triangles && call.primitive != kQuadPatch) {
    static uint32_t logged = 0;
    if (LogLimited(logged, 1))
      RGPU_WARN("Tessellated primitive {} not drawn", call.primitive);
    return false;
  }
  // Segments per edge are the tessellation level plus one.
  const float min_level = std::max(device.F32(d3d::kDeviceOffsetMinTessellationLevel), 0.0f) + 1.0f;
  const float max_level =
      std::max(device.F32(d3d::kDeviceOffsetMaxTessellationLevel) + 1.0f, min_level);
  float level = max_level;
  // The count is the patch count. (N&B's water: each section's patch stream is
  // sized 36 bytes x the count it draws, and its factor pass exports one
  // patch's edge factors per invocation.)
  const u32 patches = call.count;
  if ((device.U32(d3d::kDeviceOffsetTessellationControl) & 3) == 2) {
    // Adaptive: the index buffer holds each patch's edge factors (floats), from
    // the start index on. When a memexport draw in flight writes them, these
    // are from a frame or two before (DrawNeedsExportFlush does not wait for
    // them).
    const u32 edges = triangles ? 3 : 4;
    // Without them, the maximum level.
    const auto *ib = GuestPtr<const d3d::IndexBuffer>(device.U32(d3d::kDeviceOffsetIndexBuffer));
    const u8 *base = ib ? AddressPtr(ib->Address) : nullptr;
    if (base && ReadIndices(base + size_t(call.start_index) * 4, patches * edges, true,
                            d3d::IndexBufferEndian(ib->resource.Common))) {
      float highest = 0.0f;
      for (u32 bits : g_indices) {
        float factor;
        std::memcpy(&factor, &bits, 4);
        if (factor > highest && factor < 1024.0f)
          highest = factor;
      }
      level = std::clamp(highest + 1.0f, min_level, max_level);
    }
  }
  if (!patches || patches > kMaxDrawVertices)
    return false;
  constexpr u32 kMaxTessellatedVertices = 1u << 22;
  u32 segments = std::clamp(u32(std::ceil(level)), 1u, 64u);
  const u32 per_segment = triangles ? 3 : 6;  // vertices per segment^2
  while (segments > 1 &&
         uint64_t(patches) * segments * segments * per_segment > kMaxTessellatedVertices)
    --segments;

  g.vertex_count = segments * segments * per_segment;
  g.instance_count = patches;
  g.per_instance = true;
  g.first_vertex = u32(call.base_vertex);
  g.vertex_range = patches;
  tessellation[0] = triangles ? 1 : 2;
  tessellation[1] = segments;
  tessellation[2] = u32(call.base_vertex);
  // banjo-nx (banjo_gpu_tess_grid): the same triangles, indexed by grid vertex.
  if (banjo::renut_gpu::TessGridOn()) {
    if (const TessellationGrid *grid = TessellationGridFor(triangles, segments)) {
      g.indexed = true;
      g.index_count = grid->index_count;
      g.index_view = plume::RenderIndexBufferView(plume::RenderBufferReference(grid->buffer.get()),
                                                  grid->index_count * (grid->wide ? 4 : 2),
                                                  grid->wide ? plume::RenderFormat::R32_UINT
                                                             : plume::RenderFormat::R16_UINT);
      tessellation[0] = triangles ? 3 : 4;
      banjo::renut_gpu::CountTessGrid(uint64_t(patches) * g.vertex_count,
                                      uint64_t(patches) * (triangles ? (segments + 1) * (segments + 2) / 2
                                                                     : (segments + 1) * (segments + 1)));
    }
  }
  return true;
}

struct StreamSource {
  const u8 *data = nullptr;  // guest vertex 0 of the stream
  u32 stride = 0;
  u32 endian = 0;
  u32 vertex_count = 0;      // vertices available from data
  u32 cpu_address = 0;       // guest VA of data, when read through the vertex buffer
};

// 'shader_strides': the strides in the vertex shader's microcode when the draw
// fetches as the shader was bound (or baked), with no declaration set on the
// device. The GPU uses those, whatever SetStreamSource was given; D3D patches
// the stream strides in only when it binds the shader to a device
// declaration.
StreamSource GetStreamSource(const GuestDevice &device, const DrawCall &call,
                             const ShaderRecord &vs, const u32 *shader_strides, u32 stream) {
  StreamSource src;
  if (stream == 0 && call.up_vertices) {
    src.data = call.up_vertices;
    src.stride = call.up_stride;
    src.endian = kUpEndian;
    src.vertex_count = call.up_vertex_count;
    return src;
  }
  const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(stream);
  const u32 w0 = device.VertexFetchWord(fetch_index, 0);
  const u32 w1 = device.VertexFetchWord(fetch_index, 1);
  if (shader_strides)
    src.stride = shader_strides[stream];
  if (!src.stride)
    src.stride = u32(device.U8(d3d::kDeviceOffsetStreamStrides + stream)) * 4;
  if (!src.stride)
    src.stride = vs.bound_strides[stream];  // SetStreamSource(..., 0): the Bind stride
  if (!src.stride)
    src.stride = vs.fetch_strides[stream];  // or the one the shader's vfetch encodes
  src.endian = w1 & 3;
  const u32 size = w1 & 0x3FFFFFCu;
  const u32 gpu_address = w0 & ~3u;
  src.data = gpu_address ? GuestPhysicalPtr<const u8>(gpu_address) : nullptr;
  // Read through the vertex buffer's CPU address, where the game wrote it,
  // when the fetch constant is the one SetStreamSource made from that buffer
  // (its GPU address plus the stream offset).
  if (const auto *vb = GuestPtr<const d3d::VertexBuffer>(
          device.U32(d3d::kDeviceOffsetStreamSources + stream * 4))) {
    const u32 cpu_base = u32(vb->Format.dword[0]) & ~3u;
    const u32 gpu_base = d3d::CpuToGpuAddress(cpu_base);
    if (cpu_base >= 0x20000000u && gpu_address >= gpu_base &&
        gpu_address - gpu_base < (u32(vb->Format.dword[1]) & 0x3FFFFFCu)) {
      src.cpu_address = cpu_base + (gpu_address - gpu_base);
      src.data = GuestPtr<const u8>(src.cpu_address);
    }
  }
  src.vertex_count = src.stride ? size / src.stride : (size ? 1 : 0);
  return src;
}

// Host vertices of the draw's streams built on the GPU from export windows
// (ConvertExportedStreamsLocked), from its first vertex; 'bytes' 0 for the
// others.
struct GpuStreams {
  plume::RenderBufferReference ref[kMaxVertexStreams];
  u32 bytes[kMaxVertexStreams] = {};
};

// banjo-nx (2026-10-18, the deko3d water): banjo_renut_diag_stream_dump_vs names a vertex shader (hex hash); its draws'
// streams are logged (first 16): the guest source, the first two vertices as the guest has them and as converted for
// the host, and whether a cached copy is bound.
bool StreamDumpLog(const ShaderRecord &vs, u32 stream, const StreamSource &src, const HostVertexStream &hs,
                   const u8 *guest, u32 first, u32 count, const DrawCall &call) {
  static const uint64_t want = [] {
    const std::string v = REXCVAR_GET(banjo_renut_diag_stream_dump_vs);
    return v.empty() ? 0ull : uint64_t(std::strtoull(v.c_str(), nullptr, 16));
  }();
  if (!want || vs.hash != want)
    return false;
  static uint32_t seen = 0;
  if (seen++ >= 16 && seen % 64 != 0)  // the first 16, then every 64th
    return false;
  std::string guest_words, host_words;
  if (guest && count) {
    const u32 n = std::min<u32>(src.stride / 4, 16);
    for (u32 v = 0; v < std::min<u32>(count, 2); ++v) {
      for (u32 i = 0; i < n; ++i) {
        u32 w;
        std::memcpy(&w, guest + size_t(v) * src.stride + i * 4, 4);
        guest_words += fmt::format("{:08X} ", w);
      }
      guest_words += "| ";
    }
    std::vector<u8> host(size_t(hs.host_stride) * 2 + 16);
    ConvertVertices(hs, guest, src.stride, std::min<u32>(count, 2), src.endian, host.data());
    for (u32 i = 0; i < std::min<u32>(hs.host_stride * 2 / 4, 32); ++i) {
      u32 w;
      std::memcpy(&w, host.data() + i * 4, 4);
      host_words += fmt::format("{:08X} ", w);
    }
  }
  RGPU_INFO("[streamdump] vs {:016X} stream {} cpu {:08X} stride {} host stride {} endian {} first {} count {} prim {} "
            "draw count {}: guest {}host {}",
            vs.hash, stream, src.cpu_address, src.stride, hs.host_stride, src.endian, first, count, call.primitive,
            call.count, guest_words, host_words);
  return true;
}

bool BindStreams(const GuestDevice &device, const DrawCall &call, const ShaderRecord &vs,
                 const u32 *shader_strides, const HostVertexLayout &layout, uint64_t layout_hash,
                 const Geometry &g, const GpuStreams &gpu_streams) {
  plume::RenderCommandList *cmd = State().command_list;
  // sa2-nx (2026-10-20, sa2_renut_stream_mask): the used streams by their mask, in the same order (16 checks a draw
  // before, 1.3 % of the render thread in the second console run).
  static const bool stream_mask = REXCVAR_GET(sa2_renut_stream_mask);
  for (u32 left = stream_mask ? layout.used_mask : (1u << kMaxVertexStreams) - 1u; left; left &= left - 1) {
    const u32 stream = u32(std::countr_zero(left));
    const HostVertexStream &hs = layout.streams[stream];
    if (!hs.used)
      continue;
    if (gpu_streams.bytes[stream]) {
      {
        static const uint64_t want = [] {
          const std::string v = REXCVAR_GET(banjo_renut_diag_stream_dump_vs);
          return v.empty() ? 0ull : uint64_t(std::strtoull(v.c_str(), nullptr, 16));
        }();
        static uint32_t seen = 0;
        if (want && vs.hash == want && (seen++ < 16 || seen % 64 == 0))
          RGPU_INFO("[streamdump] vs {:016X} stream {}: the GPU-converted exported stream ({} bytes)", vs.hash, stream,
                    gpu_streams.bytes[stream]);
      }
      const plume::RenderVertexBufferView view(gpu_streams.ref[stream], gpu_streams.bytes[stream]);
      const plume::RenderInputSlot slot(
          stream, hs.host_stride,
          g.per_instance ? plume::RenderInputSlotClassification::PER_INSTANCE_DATA
                         : plume::RenderInputSlotClassification::PER_VERTEX_DATA);
      SetVertexBuffer(cmd, view, slot);
      continue;
    }
    const StreamSource src = GetStreamSource(device, call, vs, shader_strides, stream);
    // A zero stride repeats one vertex for every index.
    const bool constant = src.stride == 0;
    const u32 first = constant ? 0 : g.first_vertex;
    u32 count = constant ? 1 : g.vertex_range;
    if (first < src.vertex_count)
      count = std::min(count, src.vertex_count - first);
    else
      count = src.data ? 0 : count;
    const u32 bytes = std::max<u32>(count, 1) * hs.host_stride;
    const bool fills = src.data && count;
    const u8 *guest = fills ? src.data + size_t(first) * src.stride : nullptr;
    const bool queued = fills && !(stream == 0 && call.up_vertices);
    const StreamKey key{guest, layout_hash, stream, src.stride, count, src.endian};
    // sa2-nx (2026-10-20, sa2_renut_lean_diagnostics): the dump's check once, not a call per stream.
    static const bool stream_dump = !REXCVAR_GET(sa2_renut_lean_diagnostics) ||
                                    !REXCVAR_GET(banjo_renut_diag_stream_dump_vs).empty();
    const bool dumped = stream_dump && StreamDumpLog(vs, stream, src, hs, guest, first, count, call);
    CachedStream *cached = nullptr;
    if (queued && src.stride) {
      cached = &g_stream_memo.Get(g_stream_cache, key, true)->second;
      cached->last_used = g_stream_cache_frame;
      if (cached->copy && banjo::renut_gpu::ExactStreamsOn()) {
        // banjo-nx (2026-10-17): banjo_renut_exact_streams. The copy's guest bytes hashed whole on its first use
        // after each kick; changed, it is dropped and the stream converted below, as an uncached one.
        if (cached->proven_flush != g_flush_serial &&
            CardsProve(key.guest, size_t(key.count) * key.stride, cached->proven_flush, cached->hash)) {
          cached->proven_flush = g_flush_serial;  // banjo-nx: banjo_renut_store_cards
        } else if (cached->proven_flush != g_flush_serial) {
          const bool same = ExactHash(key.guest, size_t(key.count) * key.stride) == cached->hash;
          g_card_diag[7] += same && cached->proven_flush != UINT64_MAX && banjo::renut_gpu::StoreCardsVerifyOn();
          banjo::renut_gpu::CountExactCheck(uint64_t(key.count) * key.stride, !same,
                                            cached->exact_frame == g_stream_cache_frame);
          cached->exact_frame = g_stream_cache_frame;
          if (same) {
            cached->proven_flush = g_flush_serial;
          } else {
            DropCachedCopy(*cached);
            cached->stable = 0;
            cached->checked_frame = UINT64_MAX;
            cached->dynamic = ++cached->drops >= kMaxCacheDrops;
          }
        }
      } else if (cached->copy && CacheCheckDue(cached->checked_frame)) {
        cached->checked_frame = g_stream_cache_frame;
        g_stream_verifier.Submit(key, cached->hash);
      }
      if (cached->copy) {
        if (dumped)
          RGPU_INFO("[streamdump] stream {}: bound the cached copy ({} bytes)", stream, cached->bytes);
        const plume::RenderVertexBufferView view(cached->copy.Ref(), cached->bytes);
        const plume::RenderInputSlot slot(
            stream, hs.host_stride,
            g.per_instance ? plume::RenderInputSlotClassification::PER_INSTANCE_DATA
                           : plume::RenderInputSlotClassification::PER_VERTEX_DATA);
        SetVertexBuffer(cmd, view, slot);
        continue;
      }
    }
    const UploadAllocation *queued_alloc = queued ? FindQueuedStream(key) : nullptr;
    const bool reused = queued_alloc != nullptr;
    UploadAllocation alloc = reused ? *queued_alloc : Video::UploadsLocked().Allocate(bytes, 16);
    if (!alloc)
      return false;
    // Conversion writes every vertex; only an unfilled buffer needs zeros.
    if (!fills)
      std::memset(alloc.cpu, 0, bytes);
    if (fills && !reused) {
      if (call.up_vertices && stream == 0) {
        // A copy taken at the call (queued.cpp).
        ConvertVertices(hs, guest, src.stride, count, src.endian, static_cast<u8 *>(alloc.cpu));
      } else {
        PendingStreamFill fill;
        fill.stream = hs;
        fill.guest = guest;
        fill.stride = src.stride;
        fill.count = count;
        fill.endian = src.endian;
        fill.host = static_cast<u8 *>(alloc.cpu);
        fill.key = key;
        fill.cacheable = cached && !cached->dynamic;
        fill.dynamic = cached && cached->dynamic;
        g_stream_fills.push_back(std::move(fill));
        AddQueuedStream(key, alloc);
      }
    }
    const plume::RenderVertexBufferView view(alloc.ref, bytes);
    const plume::RenderInputSlot slot(stream, constant ? 0 : hs.host_stride,
                                      g.per_instance
                                          ? plume::RenderInputSlotClassification::PER_INSTANCE_DATA
                                          : plume::RenderInputSlotClassification::PER_VERTEX_DATA);
    SetVertexBuffer(cmd, view, slot);
  }

  if (!g_bound.zero_stream) {
    g_bound.zero_stream = Video::UploadsLocked().Allocate(kZeroStreamSize, 16);
    if (!g_bound.zero_stream)
      return false;
    std::memset(g_bound.zero_stream.cpu, 0, kZeroStreamSize);
  }
  const plume::RenderVertexBufferView zero_view(g_bound.zero_stream.ref, kZeroStreamSize);
  const plume::RenderInputSlot zero_slot(kZeroStreamSlot, 0);
  SetVertexBuffer(cmd, zero_view, zero_slot);
  return true;
}

// The vertex inputs the shader reads from its declaration by an index other
// than the vertex index (vfetchBound): each described from the declaration's
// element for it. Returns the fetch constants (bit i = index 64 + i) whose
// buffers those reads need copied.
u32 DescribeBoundFetches(const GuestDevice &device, const DrawCall &call, const ShaderRecord &vs,
                         const VertexDeclarationRecord &declaration, const u32 *shader_strides,
                         SharedConstants &sc) {
  if (!vs.entry)
    return 0;
  const ShaderVertexInput *inputs = g_shaderVertexInputs + vs.entry->vertexInputOffset;
  const u32 count = std::min<u32>(vs.entry->vertexInputCount, kMaxBoundFetches);
  // banjo-nx (2026-10-19, render-thread proposal 21): whether the shader has any input fetched by another index, once
  // per shader entry (static): most have none, and their draws skip the scan of cold input records.
  struct BoundSummary {
    const ShaderCacheEntry *entry = nullptr;
    bool any = false;
  };
  static BoundSummary summaries[256];
  const uintptr_t a = reinterpret_cast<uintptr_t>(vs.entry);
  BoundSummary &summary = summaries[((a >> 3) ^ (a >> 11)) & 255];
  if (summary.entry != vs.entry) {
    summary.any = false;
    for (u32 i = 0; i < count; ++i)
      summary.any |= (inputs[i].flags & kVertexInputBoundFetch) != 0;
    summary.entry = vs.entry;
  }
  if (!summary.any)
    return 0;
  u32 mask = 0;
  for (u32 i = 0; i < count; ++i) {
    if (!(inputs[i].flags & kVertexInputBoundFetch))
      continue;
    for (const GuestVertexElement &e : declaration.elements) {
      if (e.Usage != inputs[i].usage || e.UsageIndex != inputs[i].usageIndex)
        continue;
      const u32 stream = e.Stream;
      if (stream >= kMaxVertexStreams)
        break;
      const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(stream);
      const StreamSource src = GetStreamSource(device, call, vs, shader_strides, stream);
      sc.bound_fetch[i][0] = fetch_index;
      sc.bound_fetch[i][1] = u32(e.Offset) / 4;
      sc.bound_fetch[i][2] = src.stride / 4;
      sc.bound_fetch[i][3] = BoundDeclType(u32(e.Type)) & 0x3FFFFFu;
      mask |= 1u << (fetch_index - 64);
      break;
    }
  }
  return mask;
}

bool FetchFromExportWindow(const GuestDevice &device, const DrawCall &call, u32 fetch_index,
                           u32 &slot, uint64_t &offset);
bool EnsureBuffer(std::unique_ptr<plume::RenderBuffer> &buffer, uint64_t &capacity, uint64_t size,
                  const plume::RenderBufferDesc &desc_template, const char *name);

// Copies the buffers of the fetch constants the vertex shader reads by address
// into one allocation and fills their SharedConstants slots. A buffer whose
// newest data is in a pending export's window comes from there instead: then
// the whole fetch data is put together on the GPU, in the slot's
// gpu_fetch_data, and the returned allocation's ref and gpu_address point
// there. Records copies: before the framebuffer is bound.
// banjo-nx (2026-10-18, the deko3d water): set by DrawStateLocked for draws of banjo_renut_diag_stream_dump_vs's vertex
// shader; UploadVertexFetchData then logs its fetch copies.
bool g_dump_fetch = false;

UploadAllocation UploadVertexFetchData(const GuestDevice &device, const DrawCall &call, u32 mask,
                                       SharedConstants &sc) {
  struct Copy {
    u32 index;
    const u8 *src;
    u32 size;
    u32 endian;
    bool exported;        // from the export window below
    u32 export_slot;
    uint64_t export_offset;
  };
  Copy copies[32];
  u32 copy_count = 0;
  u32 total = 16;
  bool any_exported = false;
  const u32 up_fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(0);
  for (u32 bit = 0; bit < 32; ++bit) {
    if (!(mask & (1u << bit)))
      continue;
    const u32 index = 64 + bit;
    Copy c{index, nullptr, 0, 0, false, 0, 0};
    if (index == up_fetch_index && call.up_vertices) {
      c.src = call.up_vertices;
      c.size = call.up_vertex_count * call.up_stride;
      c.endian = kUpEndian;
    } else {
      const u32 w0 = device.VertexFetchWord(index, 0);
      const u32 w1 = device.VertexFetchWord(index, 1);
      c.src = (w0 & ~3u) ? GuestPhysicalPtr<const u8>(w0 & ~3u) : nullptr;
      c.size = w1 & 0x3FFFFFCu;
      c.endian = w1 & 3;
    }
    if (!c.src)
      c.size = 0;
    c.size = std::min(c.size, kMaxFetchCopyBytes);
    if (c.size && FetchFromExportWindow(device, call, index, c.export_slot, c.export_offset))
      any_exported = c.exported = true;
    copies[copy_count++] = c;
    total += (c.size + 15u) & ~15u;
  }

  // Without exports the slots count from the start of the upload chunk, so a
  // buffer an earlier draw has queued a copy of in the same chunk is read
  // there (FetchCopy) and not copied again.
  const bool shared = !any_exported;
  // banjo-nx (2026-10-19, render-thread proposal 10): room only for the copies to make: those already queued in the
  // chunk the allocation goes to are read there (before, their room was taken anyway, and cleaned at the submit). If
  // the allocation lands in another chunk, none is (that chunk has none of them): then room for all.
  bool reused[32] = {};
  u32 needed = total;
  const plume::RenderBuffer *chunk = shared ? Video::UploadsLocked().CurrentBuffer() : nullptr;
  if (shared && chunk) {
    needed = 16;
    for (u32 i = 0; i < copy_count; ++i) {
      const Copy &c = copies[i];
      if (c.size && !c.exported && !(c.index == up_fetch_index && call.up_vertices)) {
        const FetchCopy &known = FetchCopyFor(c.src, c.size);
        reused[i] = known.generation == g_fetch_copy_generation && known.src == c.src && known.size == c.size &&
                    known.buffer == chunk;
      }
      if (!reused[i])
        needed += (c.size + 15u) & ~15u;
    }
  }
  UploadAllocation alloc = Video::UploadsLocked().Allocate(needed, 256);
  if (alloc && shared && chunk && alloc.ref.ref != chunk) {
    std::fill(std::begin(reused), std::end(reused), false);
    if (needed < total)
      alloc = Video::UploadsLocked().Allocate(total, 256);
  }
  if (!alloc)
    return alloc;
  const uint64_t chunk_offset = shared ? alloc.ref.offset : 0;
  u32 offset = 0;
  for (u32 i = 0; i < copy_count; ++i) {
    const Copy &c = copies[i];
    u8 *dst = static_cast<u8 *>(alloc.cpu) + offset;
    u32 at = u32(chunk_offset) + offset;
    if (reused[i]) {
      // Queued in this chunk by an earlier draw: read there, no room here.
      sc.vertex_fetch_slots[c.index] = FetchCopyFor(c.src, c.size).offset | c.endian;
      continue;
    }
    if (c.size && !c.exported) {
      if (c.index == up_fetch_index && call.up_vertices) {
        std::memcpy(dst, c.src, c.size);
      } else if (shared) {
        FetchCopy &known = FetchCopyFor(c.src, c.size);
        if (known.generation == g_fetch_copy_generation && known.src == c.src &&
            known.size == c.size && known.buffer == alloc.ref.ref) {
          at = known.offset;
        } else {
          g_copy_fills.push_back({c.src, dst, c.size});
          known = {c.src, c.size, g_fetch_copy_generation, alloc.ref.ref, at};
        }
      } else {
        g_copy_fills.push_back({c.src, dst, c.size});
      }
    }
    sc.vertex_fetch_slots[c.index] = at | c.endian;
    if (g_dump_fetch) {
      static uint32_t logged = 0;
      if (logged++ < 48) {
        u32 w[4] = {};
        if (c.src && c.size >= 16)
          std::memcpy(w, c.src, 16);
        RGPU_INFO("[fetchdump] fetch {} src {} size {} endian {} exported {} (slot {} offset {}) shared {} at {} chunk "
                  "offset {} guest {:08X} {:08X} {:08X} {:08X}",
                  c.index, fmt::ptr(c.src), c.size, c.endian, c.exported, c.export_slot, c.export_offset, shared, at,
                  chunk_offset, w[0], w[1], w[2], w[3]);
      }
    }
    offset += (c.size + 15u) & ~15u;
  }
  if (shared) {
    alloc.ref.offset = 0;
    alloc.gpu_address = alloc.gpu_address ? alloc.gpu_address - chunk_offset : 0;
    sc.vertex_fetch_data = alloc.gpu_address;
    // banjo-nx: the whole chunk from its start (the base), all of it allocated memory: the same for every draw of the
    // chunk, so draws keep the same SharedConstants (banjo_renut_shared_dedupe). 0 for a draw with no copies (its
    // shaders fetch nothing from memory).
    sc.vertex_fetch_bytes = copy_count ? u32(std::min<uint64_t>(alloc.chunk_size, 0xFFFFFFF0ull)) : 0u;
    return alloc;
  }
  sc.vertex_fetch_data = alloc.gpu_address;
  sc.vertex_fetch_bytes = copy_count ? total : 0u;  // banjo-nx: the region below, from its start

  // The guest buffers' copies from the upload, the exported ones from their
  // windows (raw bytes, as guest memory would hold them), each into its own
  // part of the region.
  auto &s = State();
  uint64_t &used = s.gpu_fetch_data_used[s.frame];
  if (!s.gpu_fetch_data[s.frame] || used + total > s.gpu_fetch_data_capacity[s.frame]) {
    // The draws before still read the old buffer, retired with the slot.
    if (!EnsureBuffer(s.gpu_fetch_data[s.frame], s.gpu_fetch_data_capacity[s.frame], used + total,
                      plume::RenderBufferDesc::DefaultBuffer(0, AddressableBufferFlags()),
                      "renut gpu fetch data")) {
      return UploadAllocation{};
    }
    used = 0;
  }
  plume::RenderBuffer *dest = s.gpu_fetch_data[s.frame].get();
  const uint64_t region = used;
  used = (used + total + 255u) & ~uint64_t(255);
  plume::RenderCommandList *cmd = s.command_list;
  plume::RenderBufferBarrier to_copy[kFramesInFlight + 1];
  u32 barrier_count = 0;
  to_copy[barrier_count++] = plume::RenderBufferBarrier(dest, plume::RenderBufferAccess::WRITE);
  for (u32 slot = 0; slot < kFramesInFlight; ++slot) {
    if (s.memexport_buffer[slot]) {
      to_copy[barrier_count++] =
          plume::RenderBufferBarrier(s.memexport_buffer[slot].get(), plume::RenderBufferAccess::READ);
    }
  }
  cmd->barriers(plume::RenderBarrierStage::COPY, to_copy, barrier_count);
  offset = 0;
  for (u32 i = 0; i < copy_count; ++i) {
    const Copy &c = copies[i];
    if (c.size) {
      const plume::RenderBufferReference to(dest, region + offset);
      if (c.exported) {
        cmd->copyBufferRegion(
            to, plume::RenderBufferReference(s.memexport_buffer[c.export_slot].get(), c.export_offset),
            c.size);
      } else {
        cmd->copyBufferRegion(
            to, plume::RenderBufferReference(alloc.ref.ref, alloc.ref.offset + offset), c.size);
      }
    }
    offset += (c.size + 15u) & ~15u;
  }
  // Read by the vertex shader (as a root SRV on D3D12).
  to_copy[0] = plume::RenderBufferBarrier(dest, plume::RenderBufferAccess::READ);
  for (u32 i = 1; i < barrier_count; ++i)
    to_copy[i].accessBits = plume::RenderBufferAccess::WRITE;
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS_AND_COMPUTE, to_copy, 1);
  if (barrier_count > 1)
    cmd->barriers(plume::RenderBarrierStage::GRAPHICS, to_copy + 1, barrier_count - 1);
  g_bound.framebuffer = nullptr;  // the copies end any render pass
  alloc.ref = plume::RenderBufferReference(dest, region);
  alloc.gpu_address = UsesVulkanBindings() ? dest->getDeviceAddress() + region : 0;  // banjo-nx: and deko3d
  sc.vertex_fetch_data = alloc.gpu_address;
  return alloc;
}

// ---------------------------------------------------------------------------

// banjo-nx (banjo_gpu_bool_spec): the bools a shader's SPIR-V specialises, read once.
const u32 *BoolSpecMask(const ShaderRecord *r) {
  if (!r->bool_spec_read) {
    r->bool_spec_read = true;
    if (r->entry)
      ShaderBoolSpecMask(*r->entry, r->bool_spec_mask);
  }
  return r->bool_spec_mask;
}

PipelineKey MakeKey(const GuestDevice &device, const ShaderRecord *vs, const ShaderRecord *ps,
                    const VertexDeclarationRecord *declaration, const Targets &t, u32 primitive,
                    bool per_instance, const u32 *booleans, u32 alpha_test_func) {
  PipelineKey key;
  std::memset(&key, 0, sizeof(key));
  // banjo-nx (banjo_gpu_bool_spec): the draw's values of the bools its shaders specialise (the same words the shaders
  // read at run time, SharedConstants.booleans).
  if (banjo::renut_gpu::BoolSpecOn()) {
    const u32 *vm = BoolSpecMask(vs);
    const u32 *pm = ps ? BoolSpecMask(ps) : nullptr;
    bool any = false;
    for (u32 w = 0; w < 8; ++w) {
      key.bool_mask[w] = vm[w] | (pm ? pm[w] : 0u);
      key.bool_values[w] = booleans[w] & key.bool_mask[w];
      any |= key.bool_mask[w] != 0;
    }
    if (any)
      banjo::renut_gpu::CountBoolSpec(banjo::renut_gpu::BoolSpecEvent::kDraw);
  }
  const d3d::Device &dev = device.dev();
  key.vertex_shader = vs->entry;
  key.pixel_shader = ps ? ps->entry : nullptr;
  key.layout_hash = declaration->layout_hash;
  key.topology = Topology(primitive);
  key.color_count = t.color_count;
  for (uint32_t i = 0; i < t.color_count; ++i)
    key.color_formats[i] = t.colors[i]->format;
  key.depth_format = t.depth ? t.depth->format : plume::RenderFormat::UNKNOWN;
  const HostSurface *first = t.color_count ? t.colors[0] : t.depth;
  key.samples = uint32_t(first->samples);
  const d3d::ControlPacket &cp = dev.m_ControlPacket;
  key.blend_control[0] = cp.BlendControl0;
  key.blend_control[1] = cp.BlendControl1;
  key.blend_control[2] = cp.BlendControl2;
  key.blend_control[3] = cp.BlendControl3;
  key.color_mask = u32(dev.m_ValuesPacket.ColorMask) & 0xFFFF;
  key.depth_control = t.depth ? u32(cp.DepthControl) : 0;
  key.stencil_ref_mask = t.depth ? u32(dev.m_ValuesPacket.StencilRefMask) & 0xFFFFFF : 0;
  key.stencil_ref_mask_bf = t.depth ? u32(dev.m_ValuesPacket.StencilRefMaskBF) & 0xFFFFFF : 0;
  key.mode_control = u32(cp.ModeControl) & 0x7;
  key.alpha_to_coverage = (u32(cp.ColorControl) >> 4) & 1;
  if (primitive == kRectangleList) {
    if (State().rectangle_list_gs)
      key.rectangle_list = 1;
    // Rectangles are not culled. N&B's D3D clears through rectangles
    // (ClearRects_D3D, 0x822043D8) whose corners run clockwise on screen, under
    // whatever cull mode the game left set: with back faces culled and
    // counterclockwise front faces (after hitting some enemies) the clear of
    // the post-process surface was culled, so its resolve took the previous
    // frame's final image back into the bloom, which grew to white.
    key.mode_control &= ~3u;
  }
  if (primitive == kPointList && State().point_sprite_gs)
    key.point_sprite = 1;
  if (per_instance) {
    key.per_instance_streams = 1;
    // Which way the tessellated grid winds depends on how the shader weights
    // the control points, so it is not culled.
    key.mode_control &= ~3u;
  }
  // banjo-nx (banjo_gpu_blend_skip): from the fields above.
  // banjo-nx (2026-10-19, render-thread proposal 6): both masks again for the same fields they read (a one-entry memo:
  // OutputTrimMask built a BlendDesc per target at every draw). The fields: whether there is a pixel shader, the
  // targets' count and formats, their blend controls and write mask, alpha to coverage, the depth format and control.
  {
    struct MaskInputs {
      u32 has_ps, color_count, color_mask, alpha_to_coverage, depth_control;
      plume::RenderFormat color_formats[d3d::kMaxRenderTargets];
      plume::RenderFormat depth_format;
      u32 blend_control[d3d::kMaxRenderTargets];
    };
    MaskInputs in;
    std::memset(&in, 0, sizeof(in));
    in.has_ps = key.pixel_shader != nullptr;
    in.color_count = key.color_count;
    in.color_mask = key.color_mask;
    in.alpha_to_coverage = key.alpha_to_coverage;
    in.depth_control = key.depth_control;
    std::memcpy(in.color_formats, key.color_formats, sizeof(in.color_formats));
    in.depth_format = key.depth_format;
    std::memcpy(in.blend_control, key.blend_control, sizeof(in.blend_control));
    static MaskInputs last_in;
    static u32 last_skip = 0, last_trim = 0;
    static bool last_valid = false;
    if (!last_valid || std::memcmp(&in, &last_in, sizeof(in)) != 0) {
      last_skip = BlendSkipMode(key);
      last_trim = OutputTrimMask(key);
      last_in = in;
      last_valid = true;
    }
    if (banjo::renut_gpu::BlendSkipOn() && !BlendSkipExcluded(key.pixel_shader))
      key.blend_skip = last_skip;
    // banjo-nx (banjo_gpu_output_trim, package 28): from the fields above too (the same pipelines: they differ by them).
    if (banjo::renut_gpu::OutputTrimOn())
      key.output_trim = last_trim;
  }
  // banjo-nx (banjo_deko3d_alpha_spec, 2026-10-18): the alpha test's function as the pixel shader's constant 903 (+1):
  // without the test (7) no compare and no discard, and the GPU tests depth before the pixel shader.
  if (ps && banjo::renut_gpu::AlphaSpecOn())
    key.alpha_func = alpha_test_func + 1;
  // banjo-nx (2026-10-20, in-run A/B targets 15 / 16): in the off half of banjo_deko3d_light_branch's or
  // banjo_deko3d_gpr32's A/B the pipelines are built without its constant (911 / 910): keys of their own (reserved
  // bits 0 / 1), so both halves' pipelines stay built. 0 otherwise (the keys as before).
  if (ps) {
    const int ab_off = banjo::renut_gpu::g_ab_off.load(std::memory_order_relaxed);
    if (ab_off == 15 && banjo::renut_gpu::LightBranchOn())
      key.reserved |= 1u;
    else if (ab_off == 16 && banjo::renut_gpu::Gpr32On())
      key.reserved |= 2u;
  }
  return key;
}

// ---------------------------------------------------------------------------
// Memexport. N&B fills vertex buffers (and other data) from vertex shaders that
// write to memory: `mad eA, index, const0100, stream` then eM# (see memExport in
// shader_common.h). A draw whose shaders do gets a window in the export buffer
// per stream constant it uses, seeded from guest memory so unwritten bytes keep
// their value; after the draw the windows are copied to the readback buffer,
// and before anything reads that memory (a draw that reads it, a kickoff or
// present) the list is submitted and waited, and the
// results are written to guest memory, where every other path reads them from.
// Waiting at every draw instead cost a GPU round trip per export draw.

struct MemExportStream {
  u32 base = 0;  // guest physical byte address
  u32 size = 0;  // bytes
  u32 format = 0;      // color format (MemExportElementSize)
  u32 endian = 0;      // Endian128
  u32 num_format = 0;  // SurfaceNumberFormat
};

// Bytes per element of a memexport format: the game's bits per pixel for a
// format of single texels in whole dwords, which is what the shaders write
// (memExport in shader_common.h); 0 for any other.
u32 MemExportElementSize(u32 format) {
  const GpuTextureFormat f = GpuTextureFormat(format & 0x3F);
  u32 block_width, block_height;
  FormatBlockSize(f, block_width, block_height);
  const u32 bpp = FormatBitsPerPixel(f);
  return block_width == 1 && block_height == 1 && bpp % 32 == 0 && bpp <= 128 && bpp != 96
             ? bpp / 8
             : 0;
}

constexpr u32 kMaxMemExportStreams = 4;
constexpr u32 kMaxMemExportBytes = 64u << 20;

// The streams the shader's stream constants describe, laid out as N&B's own
// export passes build them (sub_82317020 before D3DDevice_EndExport): x the
// GPU address in dwords (bits 0-29) tagged 01 in bits 30-31, z the endian in
// bits 0-2, the format in 8-13 and the number format in 16-18, w the element
// count in bits 0-22 (y, z and w carry 0x4B high bits to stay floats).
void GatherMemExportStreams(const ShaderCacheEntry *entry, const FloatConstants &constants,
                            MemExportStream *streams, u32 &count) {
  if (!entry)
    return;
  // banjo-nx (2026-10-19, render-thread proposal 4): whether the shader exports at all, once per entry (static): the
  // 99 % of shaders without exports no longer read their eight cold memExportConstants words at every draw.
  struct ExportSummary {
    const ShaderCacheEntry *entry = nullptr;
    bool any = false;
  };
  static ExportSummary summaries[512];
  const uintptr_t a = reinterpret_cast<uintptr_t>(entry);
  ExportSummary &summary = summaries[((a >> 3) ^ (a >> 12)) & 511];
  if (summary.entry != entry) {
    u32 any = 0;
    for (u32 word = 0; word < 8; ++word)
      any |= entry->memExportConstants[word];
    summary.any = any != 0;
    summary.entry = entry;
  }
  if (!summary.any)
    return;
  // Only the registers the shader exports through (most draws have none).
  for (u32 word = 0; word < 8; ++word) {
    for (u32 bits = entry->memExportConstants[word]; bits; bits &= bits - 1) {
      const u32 r = word * 32 + u32(std::countr_zero(bits));
      const auto *words = reinterpret_cast<const be_u32 *>(constants.Register(r));
      const u32 x = words[0], z = words[2], w = words[3];
      const u32 element = MemExportElementSize((z >> 8) & 0x3F);
      const u32 elements = w & 0x7FFFFF;
      if ((x >> 30) != 1 || !element || !elements) {
        static uint32_t logged = 0;
        if ((x >> 30) == 1 && LogLimited(logged, 8)) {
          RGPU_WARN("Memexport stream in c{} not exported: {:08X} {:08X} {:08X} {:08X} (format "
                    "{}, {} elements)",
                    r, x, u32(words[1]), z, w, (z >> 8) & 0x3F, elements);
        }
        continue;
      }
      MemExportStream stream;
      stream.base = (x & 0x3FFFFFFF) * 4;
      stream.size = std::min(elements * element, kMaxMemExportBytes);
      stream.format = (z >> 8) & 0x3F;
      stream.endian = z & 7;
      stream.num_format = (z >> 16) & 7;
      if (stream.base >= 0x20000000u)
        continue;
      stream.size = std::min(stream.size, 0x20000000u - stream.base);
      bool known = false;
      for (u32 i = 0; i < count; ++i)
        known |= streams[i].base == stream.base && streams[i].size == stream.size;
      if (!known && count < kMaxMemExportStreams)
        streams[count++] = stream;
    }
  }
}

struct PendingExport {
  u32 base = 0;
  u32 size = 0;
  // Its window in the slot's export buffer, and its copy in the slot's
  // readback buffer (the same offset in both).
  uint64_t offset = 0;
};
// The exports a slot's lists made. They reach guest memory once the slot's
// fence is waited (detail::CompleteMemExportsLocked), a frame later; until
// then their windows stay in the slot's export buffer, where the next frame's
// draws seed from them on the GPU (SeedFromPendingExportsLocked).
struct SlotExports {
  std::vector<PendingExport> pending;
  uint64_t used = 0;
};
SlotExports g_exports[kFramesInFlight];

// The 64 KiB granules of physical memory any pending export writes: most
// ranges a draw reads touch none, and skip the lists (PendingExportSlots runs
// for every draw's streams and textures while exports are pending, which is
// always).
constexpr u32 kExportGranuleShift = 16;
constexpr u32 kExportGranules = 0x20000000u >> kExportGranuleShift;
uint64_t g_export_granules[kExportGranules / 64];

void MarkExportGranules(u32 base, u32 size) {
  if (!size)
    return;
  const u32 first = (base & 0x1FFFFFFFu) >> kExportGranuleShift;
  const u32 last = std::min((((base & 0x1FFFFFFFu) + size - 1) >> kExportGranuleShift),
                            kExportGranules - 1);
  for (u32 g = first; g <= last; ++g)
    g_export_granules[g / 64] |= uint64_t(1) << (g % 64);
}

void RebuildExportGranules() {
  std::memset(g_export_granules, 0, sizeof(g_export_granules));
  for (const SlotExports &slot : g_exports) {
    for (const PendingExport &p : slot.pending)
      MarkExportGranules(p.base, p.size);
  }
}

// A word of the bitmap at a time: the bits of the first and last words that
// are in the range, the words between whole.
bool ExportGranulesTouched(u32 base, u32 size) {
  const u32 first = (base & 0x1FFFFFFFu) >> kExportGranuleShift;
  const u32 last = std::min((((base & 0x1FFFFFFFu) + size - 1) >> kExportGranuleShift),
                            kExportGranules - 1);
  if (last < first)
    return false;
  const u32 first_word = first / 64, last_word = last / 64;
  const uint64_t first_mask = ~uint64_t(0) << (first % 64);
  const uint64_t last_mask = ~uint64_t(0) >> (63 - last % 64);
  if (first_word == last_word)
    return (g_export_granules[first_word] & first_mask & last_mask) != 0;
  if (g_export_granules[first_word] & first_mask)
    return true;
  for (u32 w = first_word + 1; w < last_word; ++w) {
    if (g_export_granules[w])
      return true;
  }
  return (g_export_granules[last_word] & last_mask) != 0;
}

bool AnyPendingExports() {
  for (const SlotExports &slot : g_exports) {
    if (!slot.pending.empty())
      return true;
  }
  return false;
}

// A GPU physical address, or a guest VA in the physical windows, as a physical
// address (other VAs come out as unrelated addresses, which at worst flush the
// exports early).
u32 PhysicalAddress(u32 address) {
  return address >= 0x20000000u ? d3d::CpuToGpuAddress(address) & 0x1FFFFFFFu : address;
}

// The slots (a mask) with a pending export that will write memory overlapping
// [address, address + size).
u32 PendingExportSlots(u32 address, u32 size) {
  if (!size)
    return 0;
  const u32 base = PhysicalAddress(address);
  if (!ExportGranulesTouched(base, size))
    return 0;
  u32 slots = 0;
  for (u32 slot = 0; slot < kFramesInFlight; ++slot) {
    for (const PendingExport &p : g_exports[slot].pending) {
      if (base < p.base + p.size && p.base < base + size) {
        slots |= 1u << slot;
        break;
      }
    }
  }
  return slots;
}

// The pending export window holding the newest data of all of [base, base +
// size) (physical): the newest pending export overlapping it, if it covers it
// whole. Its slot and the offset of 'base' in that slot's export buffer.
bool FindExportWindow(u32 base, u32 size, u32 &slot, uint64_t &offset) {
  const auto &s = State();
  // Oldest slot first, and a slot's exports in the order they were drawn.
  const PendingExport *newest = nullptr;
  u32 newest_slot = 0;
  for (u32 k = 1; k <= kFramesInFlight; ++k) {
    const u32 at = (s.frame + k) % kFramesInFlight;
    for (const PendingExport &p : g_exports[at].pending) {
      if (base < p.base + p.size && p.base < base + size) {
        newest = &p;
        newest_slot = at;
      }
    }
  }
  if (!newest || base < newest->base || base + size > newest->base + newest->size)
    return false;
  slot = newest_slot;
  offset = newest->offset + (base - newest->base);
  return true;
}

// Whether UploadVertexFetchData copies the buffer of fetch constant
// 'fetch_index' (read by vfetchMemory / vfetchBound) from a pending export's
// window on the GPU, which it does when the window holds all of it.
bool FetchFromExportWindow(const GuestDevice &device, const DrawCall &call, u32 fetch_index,
                           u32 &slot, uint64_t &offset) {
  if (call.up_vertices && fetch_index == d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(0))
    return false;
  const u32 base = device.VertexFetchWord(fetch_index, 0) & ~3u;
  const u32 size = std::min(device.VertexFetchWord(fetch_index, 1) & 0x3FFFFFCu, kMaxFetchCopyBytes);
  return base && size && PendingExportSlots(base, size) && FindExportWindow(base, size, slot, offset);
}

// A vertex stream built on the GPU from the export window that holds its
// newest data (ConvertExportedStreamsLocked).
struct ExportedStream {
  u32 slot = 0;          // whose export buffer holds the window
  uint64_t offset = 0;   // of the stream's first byte there
  u32 stride = 0;        // guest
  u32 host_stride = 0;
  u32 vertex_count = 0;  // in the stream's buffer
  u32 element_count = 0;
  u32 elements[2 * kStreamConvertMaxElements] = {};  // StreamConvertPush::elements
};

// Whether a draw can read vertex stream 'stream' from a pending export's
// window instead of guest memory: the window holds the newest data of all of
// the stream's buffer (FindExportWindow), and stream_convert_cs can build its
// host layout (word-aligned elements, few enough of them). Shader reads
// through vfetchBound get the window's bytes too (UploadVertexFetchData).
bool FindExportedStream(const GuestDevice &device, const DrawCall &call, const ShaderRecord &vs,
                        const u32 *shader_strides, const VertexDeclarationRecord &declaration,
                        u32 stream, ExportedStream &out) {
  const auto &s = State();
  if (!s.stream_convert_pipeline || stream >= kMaxVertexStreams || (stream == 0 && call.up_vertices))
    return false;
  const HostVertexStream &hs = declaration.layout.streams[stream];
  if (!hs.used)
    return false;
  const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(stream);
  const u32 base = device.VertexFetchWord(fetch_index, 0) & ~3u;
  const u32 size = device.VertexFetchWord(fetch_index, 1) & 0x3FFFFFCu;
  if (!base || !size || !PendingExportSlots(base, size))
    return false;
  const StreamSource src = GetStreamSource(device, call, vs, shader_strides, stream);
  if (!src.stride || src.stride % 4 || src.stride / 4 > kStreamConvertMaxStrideWords ||
      hs.host_stride % 4 || hs.elements.size() > kStreamConvertMaxElements) {
    return false;
  }
  u32 elements[2 * kStreamConvertMaxElements] = {};
  for (size_t i = 0; i < hs.elements.size(); ++i) {
    const HostVertexElement &e = hs.elements[i];
    if (e.guest_offset % 4 || e.guest_offset + 4 > src.stride)
      return false;
    const bool expand = e.conversion == ElementConversion::ExpandFloat;
    // As ConvertVertices: swapping the halves too is the endian mode ^ 3.
    const u32 endian = !expand && e.swap_halves ? src.endian ^ 3 : src.endian;
    u32 type = e.type.format | (e.type.is_signed ? 1u << 8 : 0u) | (e.type.is_integer ? 1u << 9 : 0u);
    for (u32 c = 0; c < 4; ++c)
      type |= u32(e.type.swizzle[c] & 7) << (10 + 3 * c);
    elements[2 * i] = (e.guest_offset / 4) | (e.host_offset / 4) << 8 | endian << 16 |
                      (expand ? 1u : 0u) << 18 | (e.host_size / 4 & 7) << 19;
    elements[2 * i + 1] = type;
  }
  if (!FindExportWindow(base, size, out.slot, out.offset))
    return false;
  out.stride = src.stride;
  out.host_stride = hs.host_stride;
  out.vertex_count = size / src.stride;
  out.element_count = u32(hs.elements.size());
  std::memcpy(out.elements, elements, sizeof(elements));
  return true;
}

// Why a draw needs the pending exports in guest memory first (see
// DrawNeedsExportFlush).
enum class ExportRead : u32 {
  None,
  Stream,    // a declared vertex stream
  Fetch,     // a vertex fetch by address (vfetchMemory)
  Index,     // the index buffer
  Texture,
  Capacity,  // its exports would not fit the readback buffer beside theirs
};

// Whether pending exports must reach guest memory before a draw, and whose
// ('slots', a mask): it reads memory they write (its vertex streams, bound or
// read by address, indices or textures), or its exports would not fit this
// slot's buffers beside theirs (growing them would lose their windows). Any
// other draw can be recorded while they are still on the GPU, and so can one
// whose streams are built from the export windows (FindExportedStream) or
// whose own exports are seeded from them (SeedFromPendingExportsLocked).
ExportRead DrawNeedsExportFlush(const GuestDevice &device, const DrawCall &call,
                                const ShaderRecord &vs, const ShaderRecord *ps,
                                const VertexDeclarationRecord &declaration,
                                const u32 *shader_strides, const MemExportStream *exports, u32 count,
                                u32 &slots) {
  const u32 current = 1u << State().frame;
  auto fetch_slots = [&](u32 fetch_index) {
    const u32 w0 = device.VertexFetchWord(fetch_index, 0);
    const u32 w1 = device.VertexFetchWord(fetch_index, 1);
    return PendingExportSlots(w0 & ~3u, w1 & 0x3FFFFFCu);
  };
  auto found = [&](ExportRead read, u32 found_slots) {
    slots = found_slots;
    return read;
  };
  u32 streams_checked = 0;
  for (const GuestVertexElement &e : declaration.elements) {
    const u32 stream = u16(e.Stream);
    if (stream >= kMaxVertexStreams || (streams_checked & (1u << stream)))
      continue;
    streams_checked |= 1u << stream;
    // A Begin/DrawVerticesUP draw's stream 0 is its own vertices, whatever
    // buffer the fetch constant still names: nothing of it is read from
    // memory.
    if (stream == 0 && call.up_vertices)
      continue;
    const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(stream);
    if (const u32 found_slots = fetch_slots(fetch_index)) {
      // A stream the host layout reads is built from the export window; one it
      // does not (no host input) is read only by vfetchBound, whose copy the
      // window supplies (UploadVertexFetchData).
      ExportedStream exported;
      u32 slot;
      uint64_t offset;
      const bool on_gpu =
          declaration.layout.streams[stream].used
              ? FindExportedStream(device, call, vs, shader_strides, declaration, stream, exported)
              : FetchFromExportWindow(device, call, fetch_index, slot, offset);
      if (!on_gpu)
        return found(ExportRead::Stream, found_slots);
    }
  }
  if (vs.entry) {
    for (u32 bits = vs.entry->vertexFetchMemoryMask; bits; bits &= bits - 1) {
      const u32 fetch_index = 64 + u32(std::countr_zero(bits));
      if (const u32 found_slots = fetch_slots(fetch_index)) {
        u32 slot;
        uint64_t offset;
        if (!FetchFromExportWindow(device, call, fetch_index, slot, offset))
          return found(ExportRead::Fetch, found_slots);
      }
    }
  }
  // A tessellated draw's "indices" are only adaptive edge factors, which set
  // its level (PrepareTessellation): the ones in guest memory, from a frame
  // before, set it as well. N&B's water computes them with memexport before
  // each draw, and waiting for them was two GPU round trips a frame.
  if (call.indexed && !call.up_indices && !call.tessellation) {
    const auto *ib = GuestPtr<const d3d::IndexBuffer>(device.U32(d3d::kDeviceOffsetIndexBuffer));
    if (ib) {
      if (const u32 found_slots = PendingExportSlots(ib->Address, ib->Size))
        return found(ExportRead::Index, found_slots);
    }
  }
  const u32 texture_mask =
      (vs.entry ? vs.entry->textureFetchMask : 0) | (ps && ps->entry ? ps->entry->textureFetchMask : 0);
  for (u32 bits = texture_mask; bits; bits &= bits - 1) {
    u32 pages[2], sizes[2];
    TextureGuestExtent(DeviceTextureFetch(device.dev(), u32(std::countr_zero(bits))), pages, sizes);
    for (u32 i = 0; i < 2; ++i) {
      if (!pages[i])
        continue;
      if (const u32 found_slots = PendingExportSlots(pages[i] << 12, sizes[i]))
        return found(ExportRead::Texture, found_slots);
    }
  }
  // banjo-nx (2026-10-19, render-thread proposal 4): the draw's exports, gathered once (DrawStateLocked).
  uint64_t bytes = 0;
  for (u32 i = 0; i < count; ++i)
    bytes += (exports[i].size + 255u) & ~255u;
  const auto &s = State();
  const uint64_t used = g_exports[s.frame].used;
  if (bytes && used &&
      used + bytes > std::min(s.memexport_capacity[s.frame], s.memexport_readback_capacity[s.frame])) {
    return found(ExportRead::Capacity, current);
  }
  return ExportRead::None;
}

// Recreates 'buffer' with at least 'size' bytes when it is smaller.
bool EnsureBuffer(std::unique_ptr<plume::RenderBuffer> &buffer, uint64_t &capacity, uint64_t size,
                  const plume::RenderBufferDesc &desc_template, const char *name) {
  if (buffer && capacity >= size)
    return true;
  uint64_t grown = std::max<uint64_t>(capacity * 2, 4u << 20);
  while (grown < size)
    grown *= 2;
  plume::RenderBufferDesc desc = desc_template;
  desc.size = grown;
  if (buffer)
    Video::RetireLocked(std::move(buffer));
  buffer = State().device->createBuffer(desc);
  capacity = buffer ? grown : 0;
  if (buffer)
    buffer->setName(name);
  return buffer != nullptr;
}

// The current slot's export buffer, in its unordered-access state (created on
// first use).
plume::RenderBuffer *MemExportBufferLocked(VideoState &s, uint64_t size = 256) {
  auto &buffer = s.memexport_buffer[s.frame];
  const bool had = buffer && s.memexport_capacity[s.frame] >= size;
  if (!EnsureBuffer(buffer, s.memexport_capacity[s.frame], size,
                    plume::RenderBufferDesc::DefaultBuffer(
                        0, StorageBufferFlags() | AddressableBufferFlags()),
                    "renut memexport buffer")) {
    return nullptr;
  }
  if (!had) {
    s.command_list->barriers(plume::RenderBarrierStage::GRAPHICS,
                             plume::RenderBufferBarrier(buffer.get(),
                                                        plume::RenderBufferAccess::WRITE));
  }
  return buffer.get();
}

// A part of a draw's export window whose seed comes from a pending export's
// window instead of guest memory.
struct SeedPiece {
  u32 slot = 0;
  uint64_t source = 0;  // in the slot's export buffer
  uint64_t dest = 0;    // in the current slot's export buffer
  u32 size = 0;
};

// Guest memory lacks what the pending exports will write there, the older
// slots' and this slot's own earlier draws': copies their windows over the
// parts of the draw's windows they overlap, each byte from the newest export
// of it (the copies of one batch are unordered, so no two overlap). Waiting
// for this slot's instead cost a GPU round trip per such draw, the whole
// frame's GPU work so far. A slot's own windows pass through its scratch
// buffer, as a buffer cannot be copied into itself. The copies wait for the
// guest seed through the buffer's unordered-access state in between.
bool SeedFromPendingExportsLocked(VideoState &s, plume::RenderBuffer *buffer,
                                  const MemExportStream *streams, u32 count, const u32 *offsets) {
  static std::vector<SeedPiece> pieces;
  static std::vector<std::pair<u32, u32>> covered;  // [begin, end), newer exports
  static std::vector<std::pair<u32, u32>> parts;
  pieces.clear();
  for (u32 i = 0; i < count; ++i) {
    const u32 stream_begin = streams[i].base, stream_end = streams[i].base + streams[i].size;
    covered.clear();
    // Newest first: this slot's latest draw, back to the oldest slot's first.
    for (u32 k = kFramesInFlight; k >= 1; --k) {
      const u32 slot = (s.frame + k) % kFramesInFlight;
      if (!s.memexport_buffer[slot])
        continue;
      const auto &pending = g_exports[slot].pending;
      for (auto p = pending.rbegin(); p != pending.rend(); ++p) {
        const u32 begin = std::max(p->base, stream_begin);
        const u32 end = std::min(p->base + p->size, stream_end);
        if (begin >= end)
          continue;
        // What of [begin, end) no newer export covers.
        parts.assign(1, {begin, end});
        for (const auto &[cb, ce] : covered) {
          for (size_t j = 0; j < parts.size();) {
            const auto [pb, pe] = parts[j];
            if (ce <= pb || pe <= cb) {
              ++j;
              continue;
            }
            parts.erase(parts.begin() + j);
            if (pb < cb)
              parts.insert(parts.begin() + j++, {pb, cb});
            if (ce < pe)
              parts.insert(parts.begin() + j++, {ce, pe});
          }
        }
        for (const auto &[pb, pe] : parts) {
          pieces.push_back({slot, p->offset + (pb - p->base),
                            offsets[i] + uint64_t(pb - stream_begin), pe - pb});
        }
        covered.push_back({begin, end});
      }
    }
  }
  if (pieces.empty())
    return true;

  // This slot's own pieces go to the scratch buffer first.
  uint64_t own_bytes = 0;
  for (const SeedPiece &piece : pieces) {
    if (piece.slot == s.frame)
      own_bytes += piece.size;
  }
  plume::RenderBuffer *scratch = nullptr;
  uint64_t scratch_offset = 0;
  if (own_bytes) {
    uint64_t &used = s.memexport_scratch_used[s.frame];
    if (!s.memexport_scratch[s.frame] || used + own_bytes > s.memexport_scratch_capacity[s.frame]) {
      // Copies recorded before still use the old one, retired with the slot.
      if (!EnsureBuffer(s.memexport_scratch[s.frame], s.memexport_scratch_capacity[s.frame],
                        used + own_bytes, plume::RenderBufferDesc::DefaultBuffer(0),
                        "renut memexport scratch")) {
        return false;
      }
      used = 0;
    }
    scratch = s.memexport_scratch[s.frame].get();
    scratch_offset = used;
    used += own_bytes;
  }

  plume::RenderCommandList *cmd = s.command_list;
  plume::RenderBufferBarrier barriers[kFramesInFlight + 1];
  u32 barrier_count = 0;
  if (scratch) {
    barriers[0] = plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::READ);
    barriers[1] = plume::RenderBufferBarrier(scratch, plume::RenderBufferAccess::WRITE);
    cmd->barriers(plume::RenderBarrierStage::COPY, barriers, 2);
    uint64_t at = scratch_offset;
    for (const SeedPiece &piece : pieces) {
      if (piece.slot != s.frame)
        continue;
      cmd->copyBufferRegion(plume::RenderBufferReference(scratch, at),
                            plume::RenderBufferReference(buffer, piece.source), piece.size);
      at += piece.size;
    }
    barriers[barrier_count++] = plume::RenderBufferBarrier(scratch, plume::RenderBufferAccess::READ);
  }
  barriers[barrier_count++] = plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::WRITE);
  for (u32 k = 1; k < kFramesInFlight; ++k) {
    const u32 slot = (s.frame + k) % kFramesInFlight;
    if (s.memexport_buffer[slot]) {
      barriers[barrier_count++] =
          plume::RenderBufferBarrier(s.memexport_buffer[slot].get(), plume::RenderBufferAccess::READ);
    }
  }
  cmd->barriers(plume::RenderBarrierStage::COPY, barriers, barrier_count);
  uint64_t at = scratch_offset;
  for (const SeedPiece &piece : pieces) {
    if (piece.slot == s.frame) {
      cmd->copyBufferRegion(plume::RenderBufferReference(buffer, piece.dest),
                            plume::RenderBufferReference(scratch, at), piece.size);
      at += piece.size;
    } else {
      cmd->copyBufferRegion(plume::RenderBufferReference(buffer, piece.dest),
                            plume::RenderBufferReference(s.memexport_buffer[piece.slot].get(),
                                                         piece.source),
                            piece.size);
    }
  }
  // Back to unordered access, as the other export buffers were.
  barrier_count = 0;
  for (u32 slot = 0; slot < kFramesInFlight; ++slot) {
    if (s.memexport_buffer[slot]) {
      barriers[barrier_count++] =
          plume::RenderBufferBarrier(s.memexport_buffer[slot].get(), plume::RenderBufferAccess::WRITE);
    }
  }
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS, barriers, barrier_count);
  return true;
}

// Seeds the draw's export windows from guest memory (and the older slots'
// pending exports) and fills its stream table. The windows follow the slot's
// earlier ones in its export buffer, which keeps them for later draws' seeds;
// returns their offsets.
bool PrepareMemExportLocked(VideoState &s, const MemExportStream *streams, u32 count,
                            SharedConstants &sc, u32 *offsets) {
  const uint64_t used = g_exports[s.frame].used;
  uint64_t total = used;
  for (u32 i = 0; i < count; ++i) {
    offsets[i] = u32(total);
    total += (streams[i].size + 255u) & ~255u;
  }
  plume::RenderBuffer *buffer = MemExportBufferLocked(s, total);
  if (!buffer || !EnsureBuffer(s.memexport_readback[s.frame], s.memexport_readback_capacity[s.frame],
                               total, plume::RenderBufferDesc::ReadbackBuffer(0),
                               "renut memexport readback")) {
    return false;
  }
  plume::RenderCommandList *cmd = s.command_list;
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::WRITE));
  for (u32 i = 0; i < count; ++i) {
    UploadAllocation seed = Video::UploadsLocked().Allocate(streams[i].size, 256);
    const u8 *guest = GuestPhysicalPtr<const u8>(streams[i].base);
    if (!seed || !guest)
      return false;
    std::memcpy(seed.cpu, guest, streams[i].size);
    cmd->copyBufferRegion(plume::RenderBufferReference(buffer, offsets[i]), seed.ref,
                          streams[i].size);
    sc.memexport_streams[i][0] = streams[i].base;
    sc.memexport_streams[i][1] = streams[i].size;
    sc.memexport_streams[i][2] = offsets[i];
  }
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::WRITE));
  return SeedFromPendingExportsLocked(s, buffer, streams, count, offsets);
}

// After the draw: copies its windows to the slot's readback buffer, pending
// until the slot's fence is waited.
void FinishMemExportLocked(VideoState &s, const MemExportStream *streams, u32 count,
                           const u32 *offsets) {
  plume::RenderCommandList *cmd = s.command_list;
  plume::RenderBuffer *buffer = s.memexport_buffer[s.frame].get();
  plume::RenderBuffer *readback = s.memexport_readback[s.frame].get();
  SlotExports &slot = g_exports[s.frame];
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::READ));
  for (u32 i = 0; i < count; ++i) {
    cmd->copyBufferRegion(plume::RenderBufferReference(readback, offsets[i]),
                          plume::RenderBufferReference(buffer, offsets[i]), streams[i].size);
    slot.pending.push_back({streams[i].base, streams[i].size, offsets[i]});
    MarkExportGranules(streams[i].base, streams[i].size);
    slot.used = offsets[i] + ((streams[i].size + 255u) & ~255u);
  }
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::WRITE));
}

// Brings the pending exports of 'slots' to guest memory, with those of every
// older slot (so a later export of the same memory lands last): waits for the
// older slots' fences, and submits the open list and waits for it when the
// current slot is one of them.
void WaitForExportsLocked(u32 slots) {
  auto &s = State();
  u32 last = 0;  // in age order: 1 is the oldest slot, kFramesInFlight the current one
  for (u32 k = 1; k <= kFramesInFlight; ++k) {
    if (slots & (1u << ((s.frame + k) % kFramesInFlight)))
      last = k;
  }
  for (u32 k = 1; k <= last; ++k) {
    const u32 slot = (s.frame + k) % kFramesInFlight;
    if (g_exports[slot].pending.empty())
      continue;
    if (slot == s.frame)
      detail::SubmitAndWaitLocked(s);
    else
      detail::WaitSlotLocked(s, slot);
    detail::CompleteMemExportsLocked(slot);
  }
}

// Builds the host vertices of the draw's streams whose newest data is in a
// pending export's window (FindExportedStream; DrawNeedsExportFlush did not
// wait for those) with stream_convert_cs, into the slot's stream buffer.
// Records dispatches: before the framebuffer is bound.
bool ConvertExportedStreamsLocked(VideoState &s, const GuestDevice &device, const DrawCall &call,
                                  const ShaderRecord &vs, const u32 *shader_strides,
                                  const VertexDeclarationRecord &declaration, const Geometry &g,
                                  GpuStreams &out) {
  if (!s.stream_convert_pipeline || !AnyPendingExports() || REXCVAR_GET(banjo_renut_diag_no_stream_convert))
    return true;
  struct Job {
    u32 stream;
    ExportedStream src;
    u32 first, count;
  };
  // banjo-nx (2026-10-19, render-thread proposal 4): storage only (ExportedStream's member initialisers zeroed all 16
  // jobs, about 1.8 KB, at every draw while exports were pending); a job is made for each stream that has one.
  alignas(Job) unsigned char job_storage[sizeof(Job) * kMaxVertexStreams];
  Job *jobs = reinterpret_cast<Job *>(job_storage);
  u32 job_count = 0;
  uint64_t total = 0;
  for (u32 stream = 0; stream < kMaxVertexStreams; ++stream) {
    if (!declaration.layout.streams[stream].used)
      continue;
    const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(stream);
    const u32 base = device.VertexFetchWord(fetch_index, 0) & ~3u;
    const u32 size = device.VertexFetchWord(fetch_index, 1) & 0x3FFFFFCu;
    if (!PendingExportSlots(base, size))
      continue;
    Job &job = *new (&jobs[job_count]) Job{stream};  // made in place, kept by the ++job_count below
    if (!FindExportedStream(device, call, vs, shader_strides, declaration, stream, job.src))
      continue;
    // The vertices BindStreams would convert.
    job.first = g.first_vertex;
    if (job.first >= job.src.vertex_count)
      continue;
    job.count = std::min(g.vertex_range, job.src.vertex_count - job.first);
    if (!job.count)
      continue;
    total += (uint64_t(job.count) * job.src.host_stride + 255u) & ~uint64_t(255);
    ++job_count;
  }
  if (!job_count)
    return true;

  // A buffer too small is replaced; the draws before still read the old one,
  // retired with the slot.
  uint64_t &used = s.exported_streams_used[s.frame];
  if (!s.exported_streams[s.frame] || used + total > s.exported_streams_capacity[s.frame]) {
    if (!EnsureBuffer(s.exported_streams[s.frame], s.exported_streams_capacity[s.frame],
                      used + total,
                      plume::RenderBufferDesc::DefaultBuffer(
                          0, StorageBufferFlags() | plume::RenderBufferFlag::VERTEX),
                      "renut exported streams")) {
      return false;
    }
    used = 0;
  }
  plume::RenderBuffer *dest = s.exported_streams[s.frame].get();
  const plume::RenderBuffer *buffers[kStreamConvertBuffers];
  for (u32 slot = 0; slot < kFramesInFlight; ++slot)
    buffers[slot] = s.memexport_buffer[slot] ? s.memexport_buffer[slot].get() : dest;
  buffers[kFramesInFlight] = dest;
  if (!s.stream_convert_set ||
      std::memcmp(buffers, s.stream_convert_set_buffers, sizeof(buffers)) != 0) {
    // Dispatches recorded before still use the old set.
    Video::RetireLocked(std::move(s.stream_convert_set));
    s.stream_convert_set = detail::CreateStreamConvertSet(s);
    if (!s.stream_convert_set)
      return false;
    for (u32 i = 0; i < kStreamConvertBuffers; ++i)
      s.stream_convert_set->setBuffer(i, buffers[i]);
    std::memcpy(s.stream_convert_set_buffers, buffers, sizeof(buffers));
  }

  plume::RenderCommandList *cmd = s.command_list;
  plume::RenderBufferBarrier barriers[kFramesInFlight + 1];
  u32 barrier_count = 0;
  barriers[barrier_count++] = plume::RenderBufferBarrier(dest, plume::RenderBufferAccess::WRITE);
  for (u32 slot = 0; slot < kFramesInFlight; ++slot) {
    if (s.memexport_buffer[slot]) {
      barriers[barrier_count++] =
          plume::RenderBufferBarrier(s.memexport_buffer[slot].get(), plume::RenderBufferAccess::WRITE);
    }
  }
  static const uint32_t kProfileLabel = gpu_profile::Label("exported stream conversion");
  gpu_profile::Mark(s, kProfileLabel);
  cmd->barriers(plume::RenderBarrierStage::COMPUTE, barriers, barrier_count);
  cmd->setComputePipelineLayout(s.stream_convert_layout.get());
  cmd->setPipeline(s.stream_convert_pipeline.get());
  cmd->setComputeDescriptorSet(s.stream_convert_set.get(), 0);
  for (u32 i = 0; i < job_count; ++i) {
    const Job &job = jobs[i];
    const u32 bytes = job.count * job.src.host_stride;
    StreamConvertPush push{};
    push.source = job.src.slot;
    push.source_offset = u32(job.src.offset + uint64_t(job.first) * job.src.stride);
    push.dest_offset = u32(used);
    push.vertices = job.count;
    push.guest_stride_words = job.src.stride / 4;
    push.host_stride_words = job.src.host_stride / 4;
    push.element_count = job.src.element_count;
    std::memcpy(push.elements, job.src.elements, sizeof(push.elements));
    cmd->setComputePushConstants(0, &push, 0, sizeof(push));  // banjo-nx: the size (the record worker copies it)
    cmd->dispatch((job.count * job.src.element_count + 63) / 64, 1, 1);
    out.ref[job.stream] = plume::RenderBufferReference(dest, used);
    out.bytes[job.stream] = bytes;
    used += (uint64_t(bytes) + 255u) & ~uint64_t(255);
  }
  barriers[0] = plume::RenderBufferBarrier(dest, plume::RenderBufferAccess::READ);
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS, barriers, barrier_count);
  // The compute pipeline replaced the graphics one (D3D12), and the barriers
  // end any render pass.
  g_bound.pipeline = nullptr;
  g_bound.framebuffer = nullptr;
  return true;
}

// Stands in for a null vertex declaration: the vertex shader fetches its data
// by address (vfetchMemory), and any input it declares reads the zero stream.
VertexDeclarationRecord &NoDeclaration() {
  static VertexDeclarationRecord record = [] {
    VertexDeclarationRecord r;
    r.layout = BuildHostVertexLayout(nullptr, 0);
    r.layout_hash = 0x4E4F44454300ull;  // any value no FNV hash of a real layout hits
    return r;
  }();
  return record;
}

} // namespace

namespace detail {

void FinishRecordingLocked(VideoState &) {
  FlushVertexFillsLocked();
  FlushTextureFillsLocked();
}

} // namespace detail

void FlushVertexFillsLocked() {
  ++g_flush_serial;  // banjo-nx: banjo_renut_exact_streams' intervals
  banjo::renut_gpu::CountKick();
  ::wwe2k14::stageprof::SpikeCount(::wwe2k14::stageprof::kSpStreamConv, g_stream_fills.size());  // wwe2k14 (2026-11-14): wwe2k14_spike_ms
  // wwe2k14 (2026-11-15, i-skin-direct, wwe2k14_skin_direct): a stream of the CPU skinning's output is copied from the
  // skinner's own conversion of it when that is current (wwe2k14_skin_direct.h; 1 only counts them). The cards are its
  // proof that no other writer followed the skinner: passed only while the generated code marks them.
  static const bool skin_direct = ::wwe2k14::skin_direct::Mode() != 0;
  u8 *const skin_cards = skin_direct && banjo::renut_gpu::StoreCardsOn() ? StoreCards() : nullptr;
  for (const PendingStreamFill &f : g_stream_fills) {
    if (!skin_direct || !::wwe2k14::skin_direct::Fill(f.stream, f.guest, f.stride, f.count, f.endian, f.host,
                                                      PhysicalOf(f.guest), skin_cards))
      ConvertVertices(f.stream, f.guest, f.stride, f.count, f.endian, f.host);
    banjo::renut_gpu::CountStreamConverted(uint64_t(f.count) * f.stride);  // wwe2k14 (i-stream-cache)
    if (f.cacheable)
      TrackConvertedStream(f);
    else
      banjo::renut_gpu::CountStreamConversion(f.dynamic ? banjo::renut_gpu::kConvDynamic
                                                        : banjo::renut_gpu::kConvUncached, 0);
  }
  g_stream_fills.clear();
  ++g_queued_generation;  // banjo-nx (2026-10-19): the table emptied
  for (const PendingCopy &c : g_copy_fills)
    std::memcpy(c.dst, c.src, c.size);
  g_copy_fills.clear();
  ++g_fetch_copy_generation;
}

void SetTilesLocked(const ClearRect *rects, u32 count) {
  g_tiles.assign(rects, rects + (rects ? count : 0));
}

u32 SetReplayPredicationLocked(u32 mask) {
  const u32 previous = g_replay_predication;
  g_replay_predication = mask;
  return previous;
}

// banjo-nx (banjo_gpu_depth_only, package 28; Unleashed / Marathon's depth-only pipelines): a draw that writes no
// colour, into a depth target, without the alpha test or alpha to coverage, keeps nothing of its pixel shader unless the
// shader kills pixels, writes depth or exports to memory (ShaderCacheEntry::shaderFlags, which the translator checks
// against the shader's own text, and memExportConstants): it is drawn without it. Depth and stencil come from the
// rasterizer either way (no SV_Depth), so the targets get the same values; the shader's constants and textures are not
// set up, and its draws share one pipeline per vertex shader and state, whose vertex outputs NVK drops (linked stages).
bool DrawsWithoutPixelShader(const GuestDevice &device, const Targets &t, const ShaderRecord &ps) {
  if (!t.depth || !ps.entry || !banjo::renut_gpu::DepthOnlyOn())
    return false;
  // sa2-nx (2026-10-20): the colour mask first (every SA2 draw writes colour: one word instead of the shader's export
  // constants); all the checks only read, so their order does not change the answer.
  const d3d::Device &dev = device.dev();
  const u32 color_mask = u32(dev.m_ValuesPacket.ColorMask) & 0xFFFF;  // MakeKey's; 4 bits per target
  if (t.color_count && (color_mask & ((1u << (4 * t.color_count)) - 1u)))
    return false;
  const ShaderCacheEntry &e = *ps.entry;
  if (e.shaderFlags & (kShaderFlagPixelKill | kShaderFlagPixelDepth))
    return false;
  for (const u32 m : e.memExportConstants) {
    if (m)
      return false;
  }
  const u32 color_control = dev.m_ControlPacket.ColorControl;
  if ((color_control & 8) && (color_control & 7) != 7)  // the alpha test, as sc.alpha_test_func
    return false;
  return ((color_control >> 4) & 1) == 0;  // alpha to coverage, as MakeKey's
}

// banjo-nx (2026-10-18, matching RenderDoc captures of Ryujinx to the game's shaders): banjo_renut_diag_draw_log_s
// seconds after the first draw, every draw of the next two frames: its shaders, counts, target and state, in order.
void DrawLog(const DrawCall &call, const Geometry &geometry, const ShaderRecord *vs, const ShaderRecord *ps,
             const Targets &targets, const PipelineKey &key, const SharedConstants &sc, u32 export_count) {
  static const int32_t at = REXCVAR_GET(banjo_renut_diag_draw_log_s);
  if (at <= 0)
    return;
  static const auto start = std::chrono::steady_clock::now();
  static uint64_t first_frame = 0;
  static uint32_t ordinal = 0;
  static uint64_t ordinal_frame = 0;
  const uint64_t frame = TextureFrameLocked();
  if (!first_frame) {
    if (std::chrono::steady_clock::now() - start < std::chrono::seconds(at))
      return;
    first_frame = frame + 1;  // from the next whole frame
  }
  if (frame < first_frame || frame > first_frame + 1)
    return;
  if (frame != ordinal_frame) {
    ordinal_frame = frame;
    ordinal = 0;
  }
  const HostSurface *c0 = targets.color_count ? targets.colors[0] : nullptr;
  RGPU_INFO("[drawlog] frame {} draw {}: vs {:016X} ps {:016X} prim {} count {} -> {} {} inst {}{} target {}x{} fmt {} "
            "x{} depth {} dc {:08X} blend {:08X} mask {:X} a2c {} vfetch {} bytes, exports {}",
            frame, ordinal++, vs ? vs->hash : 0, ps ? ps->hash : 0, call.primitive, call.count,
            geometry.indexed ? "indices" : "vertices", geometry.indexed ? geometry.index_count : geometry.vertex_count,
            geometry.instance_count, call.tessellation ? " tess" : "", c0 ? c0->width : 0, c0 ? c0->height : 0,
            c0 ? int(c0->format) : -1, targets.color_count, targets.depth ? int(targets.depth->format) : -1,
            key.depth_control, key.blend_control[0], key.color_mask, key.alpha_to_coverage, sc.vertex_fetch_bytes,
            export_count);
}

// wwe2k14 (2026-11-15, wwe2k14_run_early): the early run path's counts for the 10 s line (render thread writes, load +
// store; the report reads running totals). kEarlyHit: the early test passed; kEarlyTaken: the draw skipped the front
// half (a hit that is neither verified nor dropped); kEarlyDropped: a hit whose texture memo or push no longer held at
// the shared constants (targets and pixel-shader decision still taken, the rest derived); kEarlyVerified: a hit run
// through the full path and compared; kEarlyDifferences: compares that differed (each turns the path off). The misses
// by their first failing test: seq (not the next draw of the chain after a stored one), shape (shaders, declaration,
// primitive, exports, settings), state (device chunks, epochs, tiles, predication, A/B, memos, texture headers, target
// descriptors), push (the previous draw's push not the last, or not clean).
enum EarlyCountIndex : u32 { kEarlyHit, kEarlyTaken, kEarlyDropped, kEarlyVerified, kEarlyDifferences, kEarlyMissSeq,
                             kEarlyMissShape, kEarlyMissState, kEarlyMissPush, kEarlyCounts };
std::atomic<uint64_t> g_early_counts[kEarlyCounts];
inline void EarlyCount(u32 i) {
  g_early_counts[i].store(g_early_counts[i].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
// A verify found a difference: the early path is off for the rest of the run (the render thread writes it; relaxed:
// the report only prints it).
std::atomic<bool> g_early_disabled{false};
uint64_t g_early_hits = 0;      // early hits so far (the verify's first N and every Kth count them)

// wwe2k14 (2026-11-15, TASK 2 of i-run-emit): the early test's "state" misses by what differed (a miss counts in every
// bin that differed; the target descriptor words are read only when nothing else differed). With wwe2k14_run_emit the
// fetch and texture-word chunks never miss (the texture memo decides), and the target, 0x29C0 and predication bins count
// words that differ, not chunks.
enum EarlyStateWhy : u32 { kWhyFetch, kWhyTexWords, kWhyTargets, kWhyRender, kWhy29C0, kWhyPredication, kWhyTargetsMemo,
                           kWhyViewportMemo, kWhyTexturesMemo, kWhyKeyMemo, kWhyAb, kWhyMemExport, kWhyDesc, kWhyCount };
std::atomic<uint64_t> g_early_why[kWhyCount];

// wwe2k14 (2026-11-15, wwe2k14_run_emit; i-run-emit.md): the run emitter's counts for the 10 s line (render thread
// writes, load + store). kEmitDelta*: early hits that only the widened test let through (a chunk of the texture fetch
// constants / texture words, of the index buffer and streams, a target, 0x29C0 or predication chunk changed with its
// words the same); kEmitFilled: an early draw whose texture memo missed, filled again instead of dropped; kEmitBound:
// emitted (the bind block skipped), by class (const only / textures filled / stream chunks changed); kEmitPipe: the
// pipeline block skipped; kEmitRef*: early draws that bound in full, by the first failing hold test.
enum EmitCountIndex : u32 {
  kEmitDeltaHit, kEmitDeltaTex, kEmitDeltaStreams, kEmitDeltaTargets, kEmitDeltaViewport, kEmitFilled, kEmitBound,
  kEmitClassConst, kEmitClassTextures, kEmitClassStreams, kEmitPipe, kEmitRefPipeMemo, kEmitRefSeq, kEmitRefList,
  kEmitRefOps, kEmitRefPipeline, kEmitRefFramebuffer, kEmitRefSurfaces, kEmitRefUniforms,
  kEmitVerified, kEmitDifferences, kEmitCounts
};
std::atomic<uint64_t> g_emit_counts[kEmitCounts];
inline void EmitCount(u32 i) {
  g_emit_counts[i].store(g_emit_counts[i].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
std::atomic<bool> g_emit_disabled{false};  // a verify found a difference: the emitter is off for the run
uint64_t g_emit_draws = 0;                 // emitted and widened draws so far (the verify's first N / every Kth)
bool g_emit_dependent = false;  // this draw's early path relies on the emitter (a widened hit or a texture fill)
// The early test's delta bits (EarlyTestLocked's 'delta').
constexpr u32 kDeltaTex = 1, kDeltaStreams = 2, kDeltaTargets = 4, kDeltaViewport = 8;
// What the last chain draw that completed left bound, for the next early draw's hold test (DrawStateLocked). 'seq' is
// set to 0 at the top of every draw and to the draw's chain seq at its end, so a draw that returned early (or any
// non-chain draw) breaks the run.
struct EmitState {
  uint64_t seq = 0, generation = 0, sync = 0;
  uint64_t surface_epoch = 0, framebuffer_epoch = 0;  // right after its BindTargets (BindTargets' framebuffer memo)
  const plume::RenderFramebuffer *framebuffer = nullptr;
  const plume::RenderPipeline *pipeline = nullptr;
  uint64_t pushed_address = 0;
};
EmitState g_emit;

// A verified emitter draw (or widened hit) whose full path differs: logged, and the emitter off for the rest of the run
// (the draw keeps the full path's state; run_early stays on).
void EmitDifference(const char *field, const std::string &detail, uint64_t seq, const ShaderRecord *vs,
                    const ShaderRecord *ps) {
  EmitCount(kEmitDifferences);
  g_emit_disabled.store(true, std::memory_order_relaxed);
  static uint32_t logged = 0;
  if (logged++ < 16)
    RGPU_WARN("[runemit] DIFFERENCE: {} ({}) at emitter draw {} (chain seq {}, VS {:016X} PS {:016X}); the run emitter "
              "is off for the run (wwe2k14_run_emit_verify)",
              field, detail, g_emit_draws, seq, vs ? vs->hash : 0ull, ps ? ps->hash : 0ull);
}

// ---------------------------------------------------------------------------
// wwe2k14 (2026-11-15, wwe2k14_draw_merge; i-draw-merge.md): constants-only draws
// ---------------------------------------------------------------------------
// A "constants-only" draw is a chain draw whose previous chain draw completed just before it (no clear, resolve or
// read-back in between: SyncBound's count), with no device chunk outside the float constants changed (ChainHint covers
// every byte but the float constants), the same draw call, vertex and pixel shader records and declaration. A run is a
// maximal sequence of draws each constants-only to the one before (length 1: a draw no constants-only draw follows).
// Tier b (shipped): such a draw takes the previous draw's Geometry (when that was made with no allocation of its own and
// the index buffer object's words are the same, in the same flush interval and frame: PrepareGeometry would answer the
// same) and, when the run emitter held its binds, leaves the vertex streams the previous draw bound (BindStreams would
// bind the same views: same fetch words, strides, stream sources, vertex buffer objects' words, geometry, flush interval
// and frame, nothing bound since). Its float constants are pushed as for any draw (the per-draw data, unchanged code) and
// it is its own host draw: draw order and every pixel are the separate draws'.
enum MergeCountIndex : u32 {
  kMergeCandidates, kMergeMerged, kMergeGeoReused, kMergeVerified, kMergeDifferences,
  kMergeRefOff, kMergeRefAb, kMergeRefCap, kMergeRefVerify, kMergeRefNoBind, kMergeRefGeometry, kMergeRefStreams,
  kMergeRefExports, kMergeCallDiffers,
  kMergeRuns, kMergeLen1, kMergeLen2, kMergeLen3, kMergeLen4, kMergeLen8, kMergeLen16, kMergeRunDraws,
  kMergeVs0, kMergeVs1, kMergeVs2, kMergeVs4, kMergePs0, kMergePs1,
  kMergeFrames, kMergeAbOnFrames, kMergeAbOffFrames, kMergeAbOnDraws, kMergeAbOffDraws, kMergeAbOnNs, kMergeAbOffNs,
  kMergeCounts
};
std::atomic<uint64_t> g_merge_counts[kMergeCounts];
inline void MergeCount(u32 i, uint64_t n = 1) {
  g_merge_counts[i].store(g_merge_counts[i].load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
}
std::atomic<bool> g_merge_disabled{false};  // a verify found a difference: the merge is off for the run

// The guest memory words the skipped steps read beyond the device chunks: the index buffer object's (PrepareGeometry:
// Common, Address) and each used stream's source word and vertex buffer object's fetch words (GetStreamSource).
struct MergeGuestWords {
  u32 index[2] = {};
  u32 streams[kMaxVertexStreams][3] = {};
};
void MergeReadGuestWords(const GuestDevice &device, const DrawCall &call, u32 stream_mask, MergeGuestWords &w) {
  w = MergeGuestWords{};
  if (call.indexed && !call.up_indices) {
    if (const auto *ib = GuestPtr<const d3d::IndexBuffer>(device.U32(d3d::kDeviceOffsetIndexBuffer))) {
      w.index[0] = u32(ib->resource.Common);
      w.index[1] = u32(ib->Address);
    }
  }
  for (u32 m = stream_mask; m; m &= m - 1) {
    const u32 stream = u32(std::countr_zero(m));
    if (stream >= kMaxVertexStreams)
      break;
    const u32 va = device.U32(d3d::kDeviceOffsetStreamSources + stream * 4);
    w.streams[stream][0] = va;
    if (const auto *vb = va ? GuestPtr<const d3d::VertexBuffer>(va) : nullptr) {
      w.streams[stream][1] = u32(vb->Format.dword[0]);
      w.streams[stream][2] = u32(vb->Format.dword[1]);
    }
  }
}
bool SameGuestWords(const MergeGuestWords &a, const MergeGuestWords &b) {
  return std::memcmp(&a, &b, sizeof(a)) == 0;  // plain u32 arrays: no padding
}
bool SameCall(const DrawCall &a, const DrawCall &b) {
  return a.primitive == b.primitive && a.indexed == b.indexed && a.start_vertex == b.start_vertex &&
         a.count == b.count && a.base_vertex == b.base_vertex && a.start_index == b.start_index &&
         a.tessellation == b.tessellation && a.up_vertices == b.up_vertices && a.up_stride == b.up_stride &&
         a.up_vertex_count == b.up_vertex_count && a.up_indices == b.up_indices &&
         a.up_indices_32 == b.up_indices_32;
}
// Field by field (what the draw, BindStreams and the shared constants read of it).
bool SameGeometry(const Geometry &a, const Geometry &b) {
  return a.indexed == b.indexed && a.index_count == b.index_count &&
         SameReference(a.index_view.buffer, b.index_view.buffer) && a.index_view.size == b.index_view.size &&
         a.index_view.format == b.index_view.format && a.vertex_count == b.vertex_count &&
         a.first_vertex == b.first_vertex && a.vertex_range == b.vertex_range &&
         a.instance_count == b.instance_count && a.per_instance == b.per_instance;
}
// What the last chain draw that completed left for the next one. 'seq' is set to 0 at the top of every draw and to the
// draw's chain seq at its end (as g_emit), so any draw that returned early, or a non-chain draw, ends the run.
struct MergeState {
  uint64_t seq = 0, sync = 0, generation = 0, flush = 0, stream_frame = 0, vb_binds = 0;
  DrawCall call;
  const ShaderRecord *vs = nullptr, *ps = nullptr;  // as found (before banjo_gpu_depth_only)
  const VertexDeclarationRecord *declaration = nullptr;
  Geometry geometry;
  bool geometry_reusable = false;  // geometry.reusable, no UP data, no tessellation
  bool streams_bound = false;      // its BindStreams ran (or was left as a merge) with no GPU-converted stream
  u32 stream_mask = 0;
  MergeGuestWords words;
};
MergeState g_merge;
uint32_t g_merge_run_len = 0;    // draws of the current run so far (natural, without the cap)
bool g_merge_run_verify = false;  // the current run is a verify run
uint64_t g_merge_runs = 0;        // runs that reached a second draw (the verify schedule counts them)
uint64_t g_merge_frame = UINT64_MAX;

void MergeCloseRun() {
  const uint32_t n = g_merge_run_len;
  g_merge_run_len = 0;
  if (!n)
    return;
  MergeCount(n == 1 ? kMergeLen1 : n == 2 ? kMergeLen2 : n == 3 ? kMergeLen3 : n < 8 ? kMergeLen4
             : n < 16 ? kMergeLen8 : kMergeLen16);
  if (n >= 2) {
    MergeCount(kMergeRuns);
    MergeCount(kMergeRunDraws, n);
  }
}

void MergeDifference(const char *field, const std::string &detail, uint64_t seq, const ShaderRecord *vs,
                     const ShaderRecord *ps) {
  MergeCount(kMergeDifferences);
  g_merge_disabled.store(true, std::memory_order_relaxed);
  static uint32_t logged = 0;
  if (logged++ < 16)
    RGPU_WARN("[merge] DIFFERENCE: {} ({}) in verify run {} (chain seq {}, VS {:016X} PS {:016X}); the draw merge is "
              "off for the run (wwe2k14_draw_merge_verify)",
              field, detail, g_merge_runs, seq, vs ? vs->hash : 0ull, ps ? ps->hash : 0ull);
}

// The A/B timer: the render thread's time in one draw, into its phase's total (only with wwe2k14_draw_merge_ab).
struct MergeAbTimer {
  bool on = false, off_phase = false;
  std::chrono::steady_clock::time_point t0;
  ~MergeAbTimer() {
    if (!on)
      return;
    const uint64_t ns = uint64_t(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    MergeCount(off_phase ? kMergeAbOffNs : kMergeAbOnNs, ns);
    MergeCount(off_phase ? kMergeAbOffDraws : kMergeAbOnDraws);
  }
};

// wwe2k14 (2026-11-11, wwe2k14_reuse_stats): on the 10 s report's thread (backend/queued.cpp SnapshotDeltaReport,
// after its lock); g_reuse_keys is the render thread's (State().mutex), so the key is read here on its own.
std::string ChainReuseReport() {
  static const bool on = REXCVAR_GET(wwe2k14_reuse_stats);
  static const bool run_on = REXCVAR_GET(sa2_renut_chain_reuse) && REXCVAR_GET(wwe2k14_draw_run);
  std::string run_line;
  if (run_on) {
    const uint64_t plain = g_draw_run_counts[0].exchange(0, std::memory_order_relaxed);
    const uint64_t by_bytes = g_draw_run_counts[1].exchange(0, std::memory_order_relaxed);
    const uint64_t misses = g_draw_run_counts[2].exchange(0, std::memory_order_relaxed);
    // hits: reused only by the byte compare; unchanged: reused with no marked chunk changed; misses: key made.
    run_line = fmt::format("; draw_run hits={} misses={} unchanged={}", by_bytes, misses, plain);
    // The misses by their first failing test (the miss_ fields sum to misses).
    uint64_t m[kRunMisses];
    for (u32 i = 0; i < kRunMisses; ++i)
      m[i] = g_draw_run_counts[3 + i].exchange(0, std::memory_order_relaxed);
    run_line += fmt::format(" (miss_seq={} miss_state={} miss_shader={} miss_layout={} miss_targets={} miss_ab={})",
                            m[kRunMissSeq], m[kRunMissState], m[kRunMissShader], m[kRunMissLayout],
                            m[kRunMissTargets], m[kRunMissAb]);
  }
#if defined(PLUME_DEKO3D)
  // wwe2k14 (2026-11-15, wwe2k14_run_fast): the chain draws whose push skipped the run lines (hits), the others
  // (misses, by their first failing test: the previous draw's push not the last one or not this list's; a fetch,
  // memexport, point list, tessellation, pixel shader presence, memexport buffer or A/B change; device chunks
  // 10112-10599 changed; targets not reused; viewport not reused), and the verify's checks and differences. The
  // render thread keeps running totals; the differences since the last line are printed.
  static const bool fast_on = REXCVAR_GET(wwe2k14_run_fast);
  if (fast_on) {
    static uint64_t last[kRunCounts] = {};
    uint64_t d[kRunCounts];
    for (u32 i = 0; i < kRunCounts; ++i) {
      const uint64_t now = g_run_counts[i].load(std::memory_order_relaxed);
      d[i] = now - last[i];
      last[i] = now;
    }
    run_line += fmt::format("; run_fast hits={} misses={} (miss_push={} miss_kind={} miss_state={} miss_targets={} "
                            "miss_viewport={}) verified={} differences={}",
                            d[kRunHit], d[kRunMiss], d[kRunMissPush], d[kRunMissKind], d[kRunMissChunks],
                            d[kRunMissTargetsNew], d[kRunMissViewport], d[kRunVerified], d[kRunDifferences]);
  }
  // wwe2k14 (2026-11-15, wwe2k14_run_early): the early run path's counts since the last line (i-run-early.md).
  static const bool early_on = fast_on && REXCVAR_GET(wwe2k14_run_early);
  if (early_on) {
    static uint64_t last[kEarlyCounts] = {};
    uint64_t d[kEarlyCounts];
    for (u32 i = 0; i < kEarlyCounts; ++i) {
      const uint64_t now = g_early_counts[i].load(std::memory_order_relaxed);
      d[i] = now - last[i];
      last[i] = now;
    }
    run_line += fmt::format("; run_early hits={} skipped={} dropped={} verified={} differences={} (misses: seq={} "
                            "shape={} state={} push={}){}",
                            d[kEarlyHit], d[kEarlyTaken], d[kEarlyDropped], d[kEarlyVerified], d[kEarlyDifferences],
                            d[kEarlyMissSeq], d[kEarlyMissShape], d[kEarlyMissState], d[kEarlyMissPush],
                            g_early_disabled.load(std::memory_order_relaxed) ? " OFF after a difference" : "");
    // wwe2k14 (2026-11-15, TASK 2 of i-run-emit): the "state" misses by what differed (several bins a miss).
    static uint64_t last_why[kWhyCount] = {};
    uint64_t w[kWhyCount];
    for (u32 i = 0; i < kWhyCount; ++i) {
      const uint64_t now = g_early_why[i].load(std::memory_order_relaxed);
      w[i] = now - last_why[i];
      last_why[i] = now;
    }
    run_line += fmt::format(" (state by cause: fetch={} texwords={} targets={} render={} 29c0={} predication={} "
                            "memo_targets={} memo_viewport={} memo_textures={} memo_key={} ab={} memexport={} desc={})",
                            w[kWhyFetch], w[kWhyTexWords], w[kWhyTargets], w[kWhyRender], w[kWhy29C0],
                            w[kWhyPredication], w[kWhyTargetsMemo], w[kWhyViewportMemo], w[kWhyTexturesMemo],
                            w[kWhyKeyMemo], w[kWhyAb], w[kWhyMemExport], w[kWhyDesc]);
  }
  // wwe2k14 (2026-11-15, wwe2k14_run_emit): the run emitter's counts since the last line (i-run-emit.md).
  static const bool emit_on = early_on && REXCVAR_GET(wwe2k14_run_emit);
  if (emit_on) {
    static uint64_t last[kEmitCounts] = {};
    uint64_t d[kEmitCounts];
    for (u32 i = 0; i < kEmitCounts; ++i) {
      const uint64_t now = g_emit_counts[i].load(std::memory_order_relaxed);
      d[i] = now - last[i];
      last[i] = now;
    }
    run_line += fmt::format("; run_emit emitted={} (const={} textures={} streams={}) pipeline={} widened={} (tex={} "
                            "streams={} targets={} viewport={}) filled={} refused: pipememo={} seq={} list={} ops={} "
                            "pipeline={} framebuffer={} surfaces={} uniforms={}; verified={} "
                            "differences={}{}",
                            d[kEmitBound], d[kEmitClassConst], d[kEmitClassTextures], d[kEmitClassStreams],
                            d[kEmitPipe], d[kEmitDeltaHit], d[kEmitDeltaTex], d[kEmitDeltaStreams],
                            d[kEmitDeltaTargets], d[kEmitDeltaViewport], d[kEmitFilled], d[kEmitRefPipeMemo],
                            d[kEmitRefSeq], d[kEmitRefList], d[kEmitRefOps], d[kEmitRefPipeline],
                            d[kEmitRefFramebuffer], d[kEmitRefSurfaces], d[kEmitRefUniforms],
                            d[kEmitVerified], d[kEmitDifferences],
                            g_emit_disabled.load(std::memory_order_relaxed) ? " OFF after a difference" : "");
  }
  // wwe2k14 (2026-11-15, wwe2k14_draw_merge; i-draw-merge.md): runs of constants-only draws and the merge's counts
  // since the last line.
  static const bool merge_on = REXCVAR_GET(wwe2k14_draw_merge);
  if (merge_on) {
    static uint64_t last[kMergeCounts] = {};
    uint64_t d[kMergeCounts];
    for (u32 i = 0; i < kMergeCounts; ++i) {
      const uint64_t now = g_merge_counts[i].load(std::memory_order_relaxed);
      d[i] = now - last[i];
      last[i] = now;
    }
    const double frames = double(std::max<uint64_t>(d[kMergeFrames], 1));
    run_line += fmt::format(
        "; draw_merge frames={} candidates={} ({:.1f}/frame) merged: tier_a=0 tier_b={} ({:.1f}/frame) geometry={} "
        "runs={} (draws in runs {}, {:.2f}/run) len: 1={} 2={} 3={} 4-7={} 8-15={} 16+={} | const diff vs groups: "
        "0={} 1={} 2-3={} 4+={} ps: 0={} 1+={} | call_differs={} | refused: off={} ab={} cap={} verify={} nobind={} "
        "geometry={} streams={} exports={}; verified={} differences={}{}",
        d[kMergeFrames], d[kMergeCandidates], double(d[kMergeCandidates]) / frames, d[kMergeMerged],
        double(d[kMergeMerged]) / frames, d[kMergeGeoReused], d[kMergeRuns], d[kMergeRunDraws],
        d[kMergeRuns] ? double(d[kMergeRunDraws]) / double(d[kMergeRuns]) : 0.0, d[kMergeLen1], d[kMergeLen2],
        d[kMergeLen3], d[kMergeLen4], d[kMergeLen8], d[kMergeLen16], d[kMergeVs0], d[kMergeVs1], d[kMergeVs2],
        d[kMergeVs4], d[kMergePs0], d[kMergePs1], d[kMergeCallDiffers], d[kMergeRefOff], d[kMergeRefAb],
        d[kMergeRefCap], d[kMergeRefVerify], d[kMergeRefNoBind], d[kMergeRefGeometry], d[kMergeRefStreams],
        d[kMergeRefExports], d[kMergeVerified], d[kMergeDifferences],
        g_merge_disabled.load(std::memory_order_relaxed) ? " OFF after a difference" : "");
    if (d[kMergeAbOnFrames] || d[kMergeAbOffFrames]) {
      const auto us_per = [](uint64_t ns, uint64_t n) { return n ? double(ns) / 1000.0 / double(n) : 0.0; };
      run_line += fmt::format(" | ab on: frames={} draws={} us/draw={:.2f} ms/frame={:.2f}; off: frames={} draws={} "
                              "us/draw={:.2f} ms/frame={:.2f}",
                              d[kMergeAbOnFrames], d[kMergeAbOnDraws], us_per(d[kMergeAbOnNs], d[kMergeAbOnDraws]),
                              d[kMergeAbOnFrames] ? double(d[kMergeAbOnNs]) / 1e6 / double(d[kMergeAbOnFrames]) : 0.0,
                              d[kMergeAbOffFrames], d[kMergeAbOffDraws], us_per(d[kMergeAbOffNs], d[kMergeAbOffDraws]),
                              d[kMergeAbOffFrames] ? double(d[kMergeAbOffNs]) / 1e6 / double(d[kMergeAbOffFrames])
                                                   : 0.0);
    }
  }
#endif
  if (!on)
    return run_line;
  static constexpr const char *kNames[kReusePaths] = {"targets", "textures", "viewport", "key", "pipeline"};
  std::string line = run_line + "; chain reuse (wwe2k14_reuse_stats) hits/misses (by bytes):";
  for (u32 p = 0; p < kReusePaths; ++p) {
    const uint64_t hits = g_reuse_counts[p][0].exchange(0, std::memory_order_relaxed);
    const uint64_t misses = g_reuse_counts[p][1].exchange(0, std::memory_order_relaxed);
    const uint64_t by_bytes = g_reuse_counts[p][2].exchange(0, std::memory_order_relaxed);
    line += fmt::format(" {} {}/{} ({})", kNames[p], hits, misses, by_bytes);
  }
  return line;
}

// sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous chain draw's targets and viewport (DrawStateLocked).
struct TargetsReuse {
  uint64_t seq = 0, epoch = 0;
  u32 va[d3d::kMaxRenderTargets + 1] = {};       // the device's render target words and its depth word
  u32 desc[d3d::kMaxRenderTargets + 1][3] = {};  // each one's Size, SurfaceInfo, Format (GetHostSurfaceLocked's)
  Targets targets;
};
TargetsReuse g_targets_reuse;
struct ViewportReuse {
  uint64_t seq = 0;
  u32 width = 0, height = 0, guest_width = 0, guest_height = 0, scale = 0, predication = 0;
  // wwe2k14 (2026-11-11, wwe2k14_reuse_bytes): the device's word at 0x29C0 and its predication word, as stored.
  u32 word_29c0 = 0, device_predication = 0;
  size_t tiles = 0;
  ViewportState viewport;
};
ViewportReuse g_viewport_reuse;

// The descriptor words GetHostSurfaceLocked reads for a surface word of the device (0 0 0 for none).
void SurfaceDescWords(u32 va, u32 out[3]) {
  out[0] = out[1] = out[2] = 0;
  if (!va)
    return;
  if (const auto *desc = GuestPtr<const d3d::SurfaceDesc>(va + sizeof(d3d::Resource))) {
    out[0] = desc->Size;
    out[1] = desc->SurfaceInfo;
    out[2] = desc->Format;
  }
}

bool SameTargets(const Targets &a, const Targets &b) {
  if (a.color_count != b.color_count || a.depth != b.depth || a.width != b.width || a.height != b.height ||
      a.scale.code != b.scale.code || a.guest_width != b.guest_width || a.guest_height != b.guest_height)
    return false;
  for (u32 i = 0; i < a.color_count; ++i)
    if (a.colors[i] != b.colors[i])
      return false;
  return true;
}

// sa2-nx (2026-10-20, sa2_renut_chain_reuse): DrawStateLocked's memo of the previous chain draw's texture and sampler
// words (described there). wwe2k14 (2026-11-15): at file scope (was a static of DrawStateLocked), as wwe2k14_run_early's
// test at the top of the draw reads it; the same object, the same use.
struct TexturesReuse {
  uint64_t seq = 0, frame = 0, epoch = 0, depth_epoch = 0;
  u32 mask = 0;
  const HostSurface *depth = nullptr;
  u32 header[32][6] = {};
  BindEffects fx[32];
  u32 indices[3][32] = {};
  u32 samplers[32] = {};
  u8 words[d3d::kTextureFetchSlots * 4] = {};  // wwe2k14 (2026-11-11, wwe2k14_reuse_bytes): the texture words
};
TexturesReuse g_textures_reuse;
// sa2-nx (2026-10-20, sa2_renut_chain_reuse): DrawStateLocked's memo of the previous chain draw's pipeline key
// (described there). wwe2k14 (2026-11-15): at file scope (was a static of DrawStateLocked) for wwe2k14_run_early's test.
struct KeyReuse {
  // These are exactly the device bytes covered by the existing key's chunk
  // test. Setters may mark a chunk even when they write its old value.
  u8 state_bytes[10599 - 10112 + 1] = {};
  uint64_t seq = 0;
  const ShaderCacheEntry *vs_entry = nullptr, *ps_entry = nullptr;
  uint64_t layout_hash = 0, surface_epoch = 0;
  u32 primitive = 0, alpha_test_func = 0, color_count = 0;
  bool per_instance = false;
  int ab_off = 0;
  HostSurface *colors[d3d::kMaxRenderTargets] = {};
  HostSurface *depth = nullptr;
  PipelineKey key{};
};
KeyReuse g_key_reuse;

// wwe2k14 (2026-11-15, wwe2k14_run_early; i-run-early.md): what the last chain draw that completed through the pushed
// path derived in the front half of DrawStateLocked, for the next chain draw's early test. 'seq' is that draw's chain
// seq, written only when the draw returned true having pushed as a 'clean' run draw (no fetches, exports, points or
// tessellation); 0: nothing to take. The other memos (targets, textures, viewport, key) hold the rest.
struct EarlyState {
  uint64_t seq = 0;
  const ShaderRecord *vs = nullptr, *ps_found = nullptr;  // as looked up from the device's shader words
  const ShaderCacheEntry *vs_entry = nullptr, *ps_entry = nullptr;  // ps_entry: ps_found's
  const VertexDeclarationRecord *declaration = nullptr;
  const u32 *shader_strides = nullptr;
  uint64_t layout_hash = 0;
  u32 primitive = 0;
  u32 texture_mask = 0;
  ShaderRecord *ps_drawn = nullptr;  // after DrawsWithoutPixelShader (null: drawn without its pixel shader)
  bool depth_dropped = false;        // wwe2k14_depth_unused took the depth target off
  Targets targets;                   // as drawn (after wwe2k14_depth_unused)
};
EarlyState g_early;
// What the early path would have used, for a verified hit (filled only then; compared along the full path).
struct EarlyExpect {
  Targets targets;
  const ShaderRecord *ps = nullptr;
  u32 texture_mask = 0;
  ViewportState viewport;
  SharedConstants sc;  // the pushed buffer's bytes (the early draw's shared constants but for tessellation[3])
};
EarlyExpect g_early_expect;

// The early test's device chunks, as one mask over ChainHint::changed: the texture fetch constants (1152-1775) and
// texture words (12920-13023) the texture memo reads; the bool constants and render state packets (10112-10599:
// booleans, alpha test, depth control, colour mask, viewport packets, the key's state); the target words (12816-12835);
// the word at 0x29C0 and the predication (ComputeViewport's).
struct EarlyChunkMask {
  uint64_t w[2] = {};
};
constexpr EarlyChunkMask MakeEarlyChunkMask() {
  EarlyChunkMask m;
  constexpr u32 kRanges[][2] = {{1152, 1775},
                                {10112, 10599},
                                {12816, 12835},
                                {12920, 13023},
                                {0x29C0, 0x29C3},
                                {d3d::kDeviceOffsetPredication, d3d::kDeviceOffsetPredication + 3}};
  for (const auto &r : kRanges)
    for (u32 c = ChainChunkOf(r[0]); c <= ChainChunkOf(r[1]); ++c)
      m.w[c / 64] |= uint64_t(1) << (c % 64);
  return m;
}
constexpr EarlyChunkMask kEarlyChunkMask = MakeEarlyChunkMask();
// wwe2k14 (2026-11-15, wwe2k14_run_emit): the chunks the widened early test still requires unchanged: the bool
// constants and render state packets (10112-10599). The others of kEarlyChunkMask are tested by what reads them: the
// texture fetch constants and texture words by the texture memo (which runs at every draw; a miss fills the textures
// again), the target words (12816-12835, sharing their chunk with the index buffer and streams 0-6) word by word as the
// targets memo's byte test does, the words at 0x29C0 and the predication (sharing their chunks with the shader words)
// as the viewport memo's byte test does. No skipped step reads anything else in those chunks: the targets block reads
// the five target words, ComputeViewport only those two words, the booleans and alpha test 10112-10599, the depth-only
// test the packets in 10112-10599, DescribeBoundFetches' mask depends on the shader entry and declaration alone.
constexpr EarlyChunkMask MakeEmitChunkMask() {
  EarlyChunkMask m;
  for (u32 c = ChainChunkOf(10112); c <= ChainChunkOf(10599); ++c)
    m.w[c / 64] |= uint64_t(1) << (c % 64);
  return m;
}
constexpr EarlyChunkMask kEmitChunkMask = MakeEmitChunkMask();

// ViewportState field by field (bit-exact; no padding compared).
bool SameViewportState(const ViewportState &a, const ViewportState &b) {
  return std::memcmp(&a.viewport, &b.viewport, sizeof(a.viewport)) == 0 &&
         std::memcmp(&a.scissor, &b.scissor, sizeof(a.scissor)) == 0 &&
         std::memcmp(a.guest_size, b.guest_size, sizeof(a.guest_size)) == 0 && a.screen_space == b.screen_space &&
         std::memcmp(a.screen_scale, b.screen_scale, sizeof(a.screen_scale)) == 0 &&
         std::memcmp(a.screen_offset, b.screen_offset, sizeof(a.screen_offset)) == 0 &&
         std::memcmp(a.pixel_origin, b.pixel_origin, sizeof(a.pixel_origin)) == 0;
}

// A verified early hit whose full path differs from what the early path would have used: logged, and the early path
// off for the rest of the run (the draw itself keeps the full path's state).
void EarlyDifference(const char *field, const std::string &detail, uint64_t seq, const ShaderRecord *vs,
                     const ShaderRecord *ps) {
  // wwe2k14 (2026-11-15, wwe2k14_run_emit): a hit only the emitter let through (or whose textures it filled) turns the
  // emitter off, not the early path.
  if (g_emit_dependent) {
    EmitDifference(field, detail, seq, vs, ps);
    return;
  }
  EarlyCount(kEarlyDifferences);
  g_early_disabled.store(true, std::memory_order_relaxed);
  static uint32_t logged = 0;
  if (logged++ < 16)
    RGPU_WARN("[runearly] DIFFERENCE: {} ({}) at early hit {} (chain seq {}, VS {:016X} PS {:016X}); the early path "
              "is off for the run (wwe2k14_run_early_verify)",
              field, detail, g_early_hits, seq, vs ? vs->hash : 0ull, ps ? ps->hash : 0ull);
}

// An early draw whose push lines did not hold after all (cannot happen: see the early test): its shared constants made
// whole from the pushed buffer, which is the previous draw's (no push since), with this draw's first vertex.
void EarlyWholeSharedConstants(SharedConstants &sc, u32 first_vertex) {
  std::memcpy(&sc, &g_bound.pushed_shared, sizeof(sc));
  sc.tessellation[3] = first_vertex;
}

#if defined(PLUME_DEKO3D)
// wwe2k14 (2026-11-15, wwe2k14_run_early): the early test, at the top of DrawStateLocked (after the shader and
// declaration lookups, the export waits and SyncBound): kEarlyHit, or the first failing test's miss count. A hit is a
// chain draw that the run test (wwe2k14_run_fast) and every memo of the front half would answer as the previous draw:
// - seq: the previous chain draw completed as a clean pushed draw (g_early.seq) and this is the next one;
// - shape: the same vertex and pixel shader records and cache entries, declaration (pointer and layout hash) and
//   shader strides, primitive (not points), no tessellation, no exports; the settings the early path relies on;
// - push: the previous draw's push was the last one (no push since in this list, the buffer valid), clean, with zero
//   fetch slots, and kept a pixel shader exactly when that draw did;
// - state: no device chunk of kEarlyChunkMask changed; the targets, textures, viewport and key memos are that draw's;
//   the surface epoch, tiles, replay predication, A/B half and memexport buffer as then; the targets' descriptor words
//   in guest memory as then. (The texture memo's own test, with the texture headers and epochs, runs where it always
//   does: a miss there drops the early path from the shared constants on, kEarlyDropped.)
// wwe2k14 (2026-11-15, wwe2k14_run_emit): 'emit' widens the state test (kEmitChunkMask; the target, 0x29C0 and
// predication words compared, which needs wwe2k14_reuse_bytes as the memos' own byte tests do; the texture memo's seq
// not required, as a texture memo miss fills the textures again); 'delta' gets the kDelta* bits of the chunks a hit had
// changed beyond the old test. Every "state" miss counts its causes (g_early_why).
u32 EarlyTestLocked(VideoState &s, const u8 *device_state, const ChainHint &chain, const ReuseKeys &keys, bool emit,
                    const ShaderRecord *vs, const ShaderRecord *ps, const VertexDeclarationRecord *declaration,
                    const u32 *shader_strides, const DrawCall &call, u32 export_count, int ab_off, u32 &delta) {
  delta = 0;
  if (!g_early.seq || chain.seq != g_early.seq + 1)
    return kEarlyMissSeq;
  if (!keys.chain_reuse || keys.chain_verify || !keys.fetch_skip || !keys.fetch_slots_skip || keys.stream_dump_vs ||
      g_run_disabled || !IsDeko3D() || !banjo::renut_gpu::PushConstantsOn() || !g_pushed_buffers.address ||
      call.primitive == kPointList || call.tessellation || export_count != 0 || vs != g_early.vs ||
      ps != g_early.ps_found || vs->entry != g_early.vs_entry || (ps ? ps->entry : nullptr) != g_early.ps_entry ||
      declaration != g_early.declaration || shader_strides != g_early.shader_strides ||
      declaration->layout_hash != g_early.layout_hash || call.primitive != g_early.primitive)
    return kEarlyMissShape;
  if (g_texture_push_seq != g_early.seq || g_texture_push_count != g_shared_pushes || !g_bound.pushed_shared_valid ||
      !g_held_fetch_slots_zero || !g_run_push.clean || g_run_push.ps != (g_early.ps_drawn != nullptr))
    return kEarlyMissPush;
  // wwe2k14 (2026-11-15, TASK 2 of i-run-emit): every state test made, its failures as bits (kWhy*), so the 10 s line
  // tells what blocks the hit rate. The tests and their outcome are the ones above this change (a hit passes them all).
  u32 why = 0;
  const uint64_t c0 = chain.changed[0], c1 = chain.changed[1];
  if (emit) {
    if ((c0 & kEmitChunkMask.w[0]) | (c1 & kEmitChunkMask.w[1]))
      why |= 1u << kWhyRender;
    if ((c0 & kEarlyChunkMask.w[0]) | (c1 & kEarlyChunkMask.w[1])) {  // a chunk only the widened test allows
      if (ChainChanged(chain, 1152, 1775) || ChainChanged(chain, 12928, 13023))
        delta |= kDeltaTex;
      if (ChainChanged(chain, 12800, 12919))  // the index buffer, stream sources and strides (and texture words 0-1)
        delta |= kDeltaStreams;
      if (ChainChanged(chain, 12816, 12835)) {
        delta |= kDeltaTargets;
        const GuestDevice device(device_state);
        bool same = keys.bytes;  // the five words GatherTargets reads (12816-12835, depth word last)
        for (u32 i = 0; same && i <= d3d::kMaxRenderTargets; ++i)
          same = device.U32(d3d::kDeviceOffsetRenderTargets + i * 4) == g_targets_reuse.va[i];
        if (!same)
          why |= 1u << kWhyTargets;
      }
      if (ChainChanged(chain, 0x29C0, 0x29C3)) {
        delta |= kDeltaViewport;
        u32 word = 0;
        std::memcpy(&word, device_state + 0x29C0, 4);
        if (!keys.bytes || word != g_viewport_reuse.word_29c0)
          why |= 1u << kWhy29C0;
      }
      if (ChainChanged(chain, d3d::kDeviceOffsetPredication, d3d::kDeviceOffsetPredication + 3)) {
        delta |= kDeltaViewport;
        u32 word = 0;
        std::memcpy(&word, device_state + d3d::kDeviceOffsetPredication, 4);
        if (!keys.bytes || word != g_viewport_reuse.device_predication)
          why |= 1u << kWhyPredication;
      }
    }
  } else if ((c0 & kEarlyChunkMask.w[0]) | (c1 & kEarlyChunkMask.w[1])) {
    if (ChainChanged(chain, 1152, 1775))
      why |= 1u << kWhyFetch;
    if (ChainChanged(chain, 12920, 13023))
      why |= 1u << kWhyTexWords;
    if (ChainChanged(chain, 12816, 12835))
      why |= 1u << kWhyTargets;
    if (ChainChanged(chain, 10112, 10599))
      why |= 1u << kWhyRender;
    if (ChainChanged(chain, 0x29C0, 0x29C3))
      why |= 1u << kWhy29C0;
    if (ChainChanged(chain, d3d::kDeviceOffsetPredication, d3d::kDeviceOffsetPredication + 3))
      why |= 1u << kWhyPredication;
  }
  // The memexport buffer MemExportBufferLocked returns with no side effect (there and big enough).
  const plume::RenderBuffer *memexport = s.memexport_buffer[s.frame].get();
  if (g_targets_reuse.seq != g_early.seq || g_targets_reuse.epoch != SurfaceEpochLocked())
    why |= 1u << kWhyTargetsMemo;
  if (g_viewport_reuse.seq != g_early.seq || g_viewport_reuse.tiles != g_tiles.size() ||
      g_viewport_reuse.predication != g_replay_predication)
    why |= 1u << kWhyViewportMemo;
  if (!emit && g_textures_reuse.seq != g_early.seq)
    why |= 1u << kWhyTexturesMemo;
  if (g_key_reuse.seq != g_early.seq)
    why |= 1u << kWhyKeyMemo;
  if (g_run_push.ab_off != ab_off || g_key_reuse.ab_off != ab_off)
    why |= 1u << kWhyAb;
  if (!memexport || s.memexport_capacity[s.frame] < 256 || static_cast<const void *>(memexport) != g_run_push.memexport)
    why |= 1u << kWhyMemExport;
  if (!why) {
    for (u32 i = 0; i <= d3d::kMaxRenderTargets; ++i) {
      u32 words[3];
      SurfaceDescWords(g_targets_reuse.va[i], words);
      if (std::memcmp(words, g_targets_reuse.desc[i], sizeof(words)) != 0) {
        why |= 1u << kWhyDesc;
        break;
      }
    }
  }
  if (why) {
    for (u32 b = why; b; b &= b - 1) {
      std::atomic<uint64_t> &n = g_early_why[std::countr_zero(b)];
      n.store(n.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    delta = 0;
    return kEarlyMissState;
  }
  return kEarlyHit;
}
#endif

// ---------------------------------------------------------------------------
// wwe2k14 (2026-11-20, wwe2k14_frame_capture): one whole frame, every draw, written to the card for offline study
// (the 30 Years of WrestleMania managers drawn dark: which draw is theirs, and what the GPU got against what the game
// set). Armed by L+R+Minus (sdk switch_input_driver.cpp, RexFrameCaptureRequest) or wwe2k14_frame_capture_s; the next
// whole frame is captured. During it the run shortcuts (run_fast / run_early / run_emit / draw_merge) are off, so every
// draw takes the full path; they come back after it. Per draw (capture_<n>.bin, tagged records; capture_<n>.txt, one
// line a draw with the checks' findings):
//  - the call, the shaders, the targets, the pipeline key, the shared constants as made and as the GPU's pushed copy;
//  - the device snapshot, the effective float constants (a replay's from its running device), and the model of what
//    the GPU's constant buffers hold (pushed or ring upload), compared register by register for the registers the
//    shaders read (CONSTDIFF);
//  - the declaration's elements, the host layout, the vertex shader's inputs, and which inputs no element feeds (they
//    read zeros: ZEROIN); per used stream, its fetch words and the first 8 vertices raw and as converted;
//  - per sampled fetch slot: the device fetch constant, the header and its format words, the descriptor index the GPU
//    reads, and what the texture cache holds there (description, upload state, hash at upload vs the guest bytes now:
//    STALE; the null texture for a fetch with a base: TEXNULL; a type-0 fetch: TYPE0; header / device data apart:
//    HDRDIFF);
//  - the guest bytes of every texture extent and vertex stream used (deduplicated, up to wwe2k14_frame_capture_mem_mb).
extern "C" uint32_t RexFrameCaptureRequests(void);  // sdk/src/input/input_system.cpp

namespace {

struct FrameCapture {
  bool active = false;
  uint64_t frame = 0;        // the frame being captured
  uint64_t armed_for = 0;    // the frame to capture (0: none)
  uint32_t taken = 0;        // captures so far
  uint32_t requests_seen = 0;
  uint32_t ordinal = 0;      // draws captured in this frame
  uint64_t mem_bytes = 0, mem_cap = 0;
  uint32_t flagged = 0;      // draws with a finding
  FILE *bin = nullptr, *txt = nullptr;
  std::string bin_path;
#if defined(PLUME_DEKO3D)
  RunKeys saved_keys;
#endif
  std::unordered_set<uint64_t> mem_done;  // (address << 32 | size) dumped
  std::unordered_map<uint32_t, CaptureTextureInfo> tex_cache;  // by descriptor slot
  std::chrono::steady_clock::time_point start;
  bool started = false;
};
FrameCapture g_capture;

void CapPut(const void *p, size_t n) {
  if (g_capture.bin)
    std::fwrite(p, 1, n, g_capture.bin);
}
template <typename T>
void CapPutV(const T &v) {
  CapPut(&v, sizeof(v));
}
void CapRecord(const char tag[4], uint32_t length) {
  CapPut(tag, 4);
  CapPutV(length);
}

// A guest physical range, once per capture (and within the cap).
void CapMemory(uint32_t physical, uint32_t size) {
  if (!physical || !size || !g_capture.bin)
    return;
  physical &= 0x1FFFFFFFu;  // the 512 MB physical space (GuestPhysicalPtr's range)
  size = std::min<uint32_t>({size, 8u << 20, 0x20000000u - physical});
  const uint64_t key = (uint64_t(physical) << 32) | size;
  if (!g_capture.mem_done.insert(key).second)
    return;
  if (g_capture.mem_bytes + size > g_capture.mem_cap)
    return;
  const u8 *src = GuestPhysicalPtr<const u8>(physical);
  if (!src)
    return;
  g_capture.mem_bytes += size;
  CapRecord("MEMR", 8 + size);
  CapPutV(physical);
  CapPutV(size);
  CapPut(src, size);
}

void FrameCaptureOpen(uint64_t frame) {
  auto &c = g_capture;
  const std::string base = fmt::format("capture_{}", c.taken);
  c.bin_path = banjo::renut_gpu::NextToExecutable(base + ".bin").string();
  const std::string txt_path = banjo::renut_gpu::NextToExecutable(base + ".txt").string();
  c.bin = std::fopen(c.bin_path.c_str(), "wb");
  c.txt = std::fopen(txt_path.c_str(), "w");
  if (c.bin)
    std::setvbuf(c.bin, nullptr, _IOFBF, 1u << 20);
  c.active = true;
  c.frame = frame;
  c.ordinal = 0;
  c.flagged = 0;
  c.mem_bytes = 0;
  c.mem_cap = uint64_t(std::max(REXCVAR_GET(wwe2k14_frame_capture_mem_mb), 1)) << 20;
  c.mem_done.clear();
  c.tex_cache.clear();
  // Every draw through the full path while capturing.
#if defined(PLUME_DEKO3D)
  c.saved_keys = RunKeysLocked();
  g_run_keys.run_fast = g_run_keys.run_early = g_run_keys.run_emit = g_run_keys.draw_merge = false;
#endif
  const char magic[8] = {'W', 'C', 'A', 'P', 1, 0, 0, 0};
  CapPut(magic, 8);
  CapRecord("FRAM", 40);
  CapPutV(frame);
  CapPutV(uint32_t(sizeof(PipelineKey)));
  CapPutV(uint32_t(sizeof(SharedConstants)));
  CapPutV(uint32_t(d3d::kDeviceSnapshotSize));
  CapPutV(uint32_t(sizeof(CaptureTextureInfo)));
  CapPutV(uint32_t(IsDeko3D() ? 1 : 0));
  CapPutV(uint32_t(banjo::renut_gpu::PushConstantsOn() ? 1 : 0));
  CapPutV(uint32_t(ResolutionScale().code));
  CapPutV(uint32_t(0));
  if (c.txt)
    std::fprintf(c.txt, "frame capture %u, frame %llu (deko3d %d, pushed constants %d)\n", c.taken,
                 (unsigned long long)frame, IsDeko3D() ? 1 : 0, banjo::renut_gpu::PushConstantsOn() ? 1 : 0);
  RGPU_WARN("[capture] frame {}: capture {} started ({})", frame, c.taken, c.bin_path);
}

void FrameCaptureClose() {
  auto &c = g_capture;
  if (c.bin) {
    CapRecord("END ", 0);
    std::fclose(c.bin);
  }
  if (c.txt) {
    std::fprintf(c.txt, "end: %u draws, %u with a finding, %llu MB of guest memory\n", c.ordinal, c.flagged,
                 (unsigned long long)(c.mem_bytes >> 20));
    std::fclose(c.txt);
  }
  c.bin = c.txt = nullptr;
#if defined(PLUME_DEKO3D)
  g_run_keys = c.saved_keys;
#endif
  c.active = false;
  c.tex_cache.clear();
  c.mem_done.clear();
  RGPU_WARN("[capture] frame {}: capture {} done: {} draws ({} with a finding), {} MB of guest memory, {}", c.frame,
            c.taken, c.ordinal, c.flagged, c.mem_bytes >> 20, c.bin_path);
  ++c.taken;
}

// At the top of every draw: arms on a request, opens at the next frame, closes after it.
void FrameCaptureTick() {
  auto &c = g_capture;
  const uint64_t frame = TextureFrameLocked();
  if (c.active) {
    if (frame == c.frame)
      return;
    FrameCaptureClose();
  }
  static const int32_t max_taken = REXCVAR_GET(wwe2k14_frame_capture_max);
  if (c.taken >= uint32_t(std::max(max_taken, 0)))
    return;
  if (!c.started) {
    c.started = true;
    c.start = std::chrono::steady_clock::now();
    c.requests_seen = RexFrameCaptureRequests();
  }
  if (!c.armed_for) {
    static const int32_t at_s = REXCVAR_GET(wwe2k14_frame_capture_s);
    static bool timed_done = false;
    const uint32_t requests = RexFrameCaptureRequests();
    bool want = requests != c.requests_seen;
    c.requests_seen = requests;
    if (!timed_done && at_s > 0 && std::chrono::steady_clock::now() - c.start >= std::chrono::seconds(at_s)) {
      timed_done = true;
      want = true;
    }
    if (want) {
      c.armed_for = frame + 1;
      RGPU_WARN("[capture] armed: frame {} is captured", c.armed_for);
    }
    return;
  }
  if (frame >= c.armed_for) {
    c.armed_for = 0;
    FrameCaptureOpen(frame);
  }
}

const CaptureTextureInfo &CapTexture(uint32_t index) {
  const uint32_t slot = index & ((1u << kResolutionScaleShift) - 1u);
  auto it = g_capture.tex_cache.find(slot);
  if (it != g_capture.tex_cache.end())
    return it->second;
  CaptureTextureInfo info;
  CaptureTextureBySlotLocked(index, info);
  if (info.found && !(info.flags & 2u)) {
    for (u32 i = 0; i < 2; ++i)
      if (info.sample_pages[i] && info.sample_sizes[i])
        CapMemory(info.sample_pages[i] << 12, info.sample_sizes[i]);
  }
  return g_capture.tex_cache.emplace(slot, info).first->second;
}

struct CapDrawHeader {
  uint32_t ordinal, flags;
  uint64_t frame;
  uint64_t vs_hash, ps_hash;
  uint32_t vs_va, ps_va, decl_va, vs_entry, ps_entry;
  uint32_t primitive, indexed, count, start_vertex, start_index;
  int32_t base_vertex;
  uint32_t up_vertices, tessellation;
  uint32_t g_indexed, index_count, vertex_count, first_vertex, vertex_range, instance_count;
  uint32_t vs_tex_mask, ps_tex_mask, pushed, replay;
  uint32_t vs_used[8], ps_used[8];
  uint32_t color_count, color_va[4], color_width[4], color_height[4], color_format[4], color_word[4];
  uint32_t depth_va, depth_format, depth_word, targets_width, targets_height, targets_scale;
};

// After the draw's binds (DrawStateLocked, beside DrawLog): everything above for this draw.
void FrameCaptureDraw(const GuestDevice &device, const u8 *device_state, const DrawCall &call, const Geometry &geometry,
                      const ShaderRecord *vs, const ShaderRecord *ps, const VertexDeclarationRecord *declaration,
                      const u32 *shader_strides, const Targets &targets, const PipelineKey &key,
                      const SharedConstants &sc, const FloatConstants &vs_constants, const FloatConstants &ps_constants,
                      const u32 *vs_used, const u32 *ps_used, bool pushed, const ReplayConstants *replay) {
  auto &c = g_capture;
  std::string findings;
  CapDrawHeader h{};
  h.ordinal = c.ordinal++;
  h.frame = c.frame;
  h.vs_hash = vs ? vs->hash : 0;
  h.ps_hash = ps ? ps->hash : 0;
  h.vs_va = device.U32(d3d::kDeviceOffsetVertexShader);
  h.ps_va = device.U32(d3d::kDeviceOffsetPixelShader);
  h.decl_va = device.U32(d3d::kDeviceOffsetVertexDeclaration);
  h.vs_entry = vs && vs->entry ? 1 : 0;
  h.ps_entry = ps && ps->entry ? 1 : 0;
  h.primitive = call.primitive;
  h.indexed = call.indexed;
  h.count = call.count;
  h.start_vertex = call.start_vertex;
  h.start_index = call.start_index;
  h.base_vertex = call.base_vertex;
  h.up_vertices = call.up_vertices ? 1 : 0;
  h.tessellation = call.tessellation ? 1 : 0;
  h.g_indexed = geometry.indexed;
  h.index_count = geometry.index_count;
  h.vertex_count = geometry.vertex_count;
  h.first_vertex = geometry.first_vertex;
  h.vertex_range = geometry.vertex_range;
  h.instance_count = geometry.instance_count;
  h.vs_tex_mask = vs && vs->entry ? vs->entry->textureFetchMask : 0;
  h.ps_tex_mask = ps && ps->entry ? ps->entry->textureFetchMask : 0;
  h.pushed = pushed;
  h.replay = replay ? 1 : 0;
  std::memcpy(h.vs_used, vs_used, sizeof(h.vs_used));
  std::memcpy(h.ps_used, ps_used, sizeof(h.ps_used));
  h.color_count = targets.color_count;
  for (u32 i = 0; i < targets.color_count && i < 4; ++i) {
    const HostSurface *t = targets.colors[i];
    if (!t)
      continue;
    h.color_va[i] = t->guest_va;
    h.color_width[i] = t->width;
    h.color_height[i] = t->height;
    h.color_format[i] = u32(t->format);
    h.color_word[i] = t->format_word;
  }
  if (targets.depth) {
    h.depth_va = targets.depth->guest_va;
    h.depth_format = u32(targets.depth->format);
    h.depth_word = targets.depth->format_word;
  }
  h.targets_width = targets.width;
  h.targets_height = targets.height;
  h.targets_scale = targets.scale.code;

  // The constants: effective guest bytes, and what the GPU's buffer model holds.
  alignas(16) u8 vs_regs[256 * 16], ps_regs[256 * 16];
  for (u32 r = 0; r < 256; ++r) {
    std::memcpy(vs_regs + r * 16, vs_constants.Register(r), 16);
    std::memcpy(ps_regs + r * 16, ps_constants.Register(r), 16);
  }
  const ConstantUpload &mvs = pushed ? g_bound.pushed_vs : g_bound.vs_constants;
  const ConstantUpload &mps = pushed ? g_bound.pushed_ps : g_bound.ps_constants;
  const auto const_diffs = [&](const ConstantUpload &m, const u8 *regs, const u32 *used, const ShaderRecord *sh,
                               const char *side) {
    const ShaderCacheEntry *lit = sh && sh->entry && sh->entry->literalCount ? sh->entry : nullptr;
    u32 diffs = 0, first = UINT32_MAX;
    for (u32 r = 0; r < 256; ++r) {
      if (!((used[r / 32] >> (r % 32)) & 1))
        continue;
      if (pushed && m.literals == lit && lit && ((m.literal_regs[r / 32] >> (r % 32)) & 1))
        continue;  // holds the shader's literal
      bool is_literal = false;
      if (lit)
        for (u32 i = 0; i < lit->literalCount && !is_literal; ++i)
          is_literal = g_shaderLiterals[lit->literalOffset + i].reg == r;
      if (is_literal)
        continue;
      const bool held = (m.valid[r / 32] >> (r % 32)) & 1;
      if (!held || std::memcmp(m.bytes + r * 16, regs + r * 16, 16) != 0) {
        ++diffs;
        if (first == UINT32_MAX)
          first = r;
      }
    }
    if (diffs)
      findings += fmt::format(" CONSTDIFF-{} {} (first c{})", side, diffs, first);
  };
  const_diffs(mvs, vs_regs, vs_used, vs, "vs");
  if (ps)
    const_diffs(mps, ps_regs, ps_used, ps, "ps");

  // Vertex inputs: those of the shader's no declaration element feeds read the zero stream.
  std::string zero_inputs;
  if (vs && vs->entry && declaration) {
    for (u32 i = 0; i < vs->entry->vertexInputCount; ++i) {
      const ShaderVertexInput &in = g_shaderVertexInputs[vs->entry->vertexInputOffset + i];
      bool fed = false;
      for (const GuestVertexElement &e : declaration->elements)
        fed |= e.Usage == in.usage && e.UsageIndex == in.usageIndex;
      if (!fed)
        zero_inputs += fmt::format("{}{}/{}", zero_inputs.empty() ? "" : ",", in.usage, in.usageIndex);
    }
  }
  if (!zero_inputs.empty())
    findings += " ZEROIN " + zero_inputs;

  // The draw record.
  const uint32_t key_size = sizeof(PipelineKey), sc_size = sizeof(SharedConstants);
  const uint32_t model_size = 256 * 16 + 32 + 32 + 4;
  CapRecord("DRAW", sizeof(h) + key_size + 2 * sc_size + d3d::kDeviceSnapshotSize + 2 * 256 * 16 + 2 * model_size);
  CapPutV(h);
  CapPut(&key, key_size);
  CapPut(&sc, sc_size);
  CapPut(&g_bound.pushed_shared, sc_size);
  CapPut(device_state, d3d::kDeviceSnapshotSize);
  CapPut(vs_regs, sizeof(vs_regs));
  CapPut(ps_regs, sizeof(ps_regs));
  for (const ConstantUpload *m : {&mvs, &mps}) {
    CapPut(m->bytes, 256 * 16);
    CapPut(m->valid, 32);
    CapPut(m->literal_regs, 32);
    const uint32_t lit_is_own = m->literals ? 1 : 0;
    CapPutV(lit_is_own);
  }

  // Declaration, host layout and shader inputs.
  {
    std::vector<u8> d;
    const auto put32 = [&](uint32_t v) { d.insert(d.end(), (u8 *)&v, (u8 *)&v + 4); };
    put32(declaration ? uint32_t(declaration->elements.size()) : 0);
    if (declaration)
      for (const GuestVertexElement &e : declaration->elements)
        d.insert(d.end(), (const u8 *)&e, (const u8 *)&e + sizeof(e));
    u32 host_elements = 0;
    if (declaration)
      for (u32 s = 0; s < kMaxVertexStreams; ++s)
        host_elements += u32(declaration->layout.streams[s].elements.size());
    put32(host_elements);
    if (declaration)
      for (u32 s = 0; s < kMaxVertexStreams; ++s)
        for (const HostVertexElement &e : declaration->layout.streams[s].elements) {
          put32(s);
          put32(declaration->layout.streams[s].host_stride);
          put32(e.guest_offset);
          put32(e.host_offset);
          put32(e.host_size);
          put32(u32(e.host_format));
          put32(u32(e.conversion) | (e.swap_halves ? 0x100u : 0u));
          put32(e.type.format | (e.type.is_signed ? 0x100u : 0u) | (e.type.is_integer ? 0x200u : 0u) |
                (u32(e.type.swizzle[0]) << 12) | (u32(e.type.swizzle[1]) << 16) | (u32(e.type.swizzle[2]) << 20) |
                (u32(e.type.swizzle[3]) << 24));
          put32(e.components);
          put32(u32(e.usage) | (u32(e.usage_index) << 8));
          put32(e.location);
        }
    const u32 inputs = vs && vs->entry ? vs->entry->vertexInputCount : 0;
    put32(inputs);
    for (u32 i = 0; i < inputs; ++i) {
      const ShaderVertexInput &in = g_shaderVertexInputs[vs->entry->vertexInputOffset + i];
      d.insert(d.end(), (const u8 *)&in, (const u8 *)&in + sizeof(in));
    }
    CapRecord("DECL", uint32_t(d.size()));
    CapPut(d.data(), d.size());
  }

  // Streams: fetch words, the first vertices raw and as converted, and the whole stream into the memory dump.
  if (vs && declaration) {
    for (u32 s = 0; s < kMaxVertexStreams; ++s) {
      const HostVertexStream &hs = declaration->layout.streams[s];
      if (!hs.used)
        continue;
      const StreamSource src = GetStreamSource(device, call, *vs, shader_strides, s);
      const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(s);
      const u32 w0 = device.VertexFetchWord(fetch_index, 0), w1 = device.VertexFetchWord(fetch_index, 1);
      const u32 first = geometry.first_vertex;
      const u32 n = 8;
      std::vector<u8> raw(size_t(n) * std::max<u32>(src.stride, 1), 0), host(size_t(n) * std::max<u32>(hs.host_stride, 1), 0);
      u32 have = 0;
      if (src.data && src.stride) {
        have = src.vertex_count > first ? std::min<u32>(n, src.vertex_count - first) : 0;
        if (have) {
          std::memcpy(raw.data(), src.data + size_t(first) * src.stride, size_t(have) * src.stride);
          ConvertVertices(hs, src.data + size_t(first) * src.stride, src.stride, have, src.endian, host.data());
        }
      }
      CapRecord("STRM", 4 * 10 + uint32_t(raw.size() + host.size()));
      CapPutV(s);
      CapPutV(fetch_index);
      CapPutV(w0);
      CapPutV(w1);
      CapPutV(src.stride);
      CapPutV(src.endian);
      CapPutV(src.vertex_count);
      CapPutV(src.cpu_address);
      CapPutV(have);
      CapPutV(hs.host_stride);
      CapPut(raw.data(), raw.size());
      CapPut(host.data(), host.size());
      if (!call.up_vertices || s != 0)
        CapMemory(w0 & ~3u, w1 & 0x3FFFFFCu);
    }
  }

  // Texture slots.
  const u32 mask = h.vs_tex_mask | h.ps_tex_mask;
  {
    std::vector<u8> d;
    const auto put32 = [&](uint32_t v) { d.insert(d.end(), (u8 *)&v, (u8 *)&v + 4); };
    put32(uint32_t(std::popcount(mask)));
    for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
      if (!(mask & (1u << r)))
        continue;
      const TextureFetch fetch = DeviceTextureFetch(device.dev(), r);
      const u32 va = device.U32(d3d::kDeviceOffsetTextures + r * 4);
      const auto *header = va ? GuestPtr<const d3d::BaseTexture>(va) : nullptr;
      u32 hdr[6] = {};
      if (header)
        for (u32 i = 0; i < 6; ++i)
          hdr[i] = header->Format.dword[i];
      put32(r);
      for (u32 i = 0; i < 6; ++i)
        put32(fetch.dword[i]);
      put32(va);
      for (u32 i = 0; i < 6; ++i)
        put32(hdr[i]);
      // The descriptor index the GPU reads: the pushed copy on deko3d (what the GPU holds), else this draw's.
      const SharedConstants &gpu_sc = pushed ? g_bound.pushed_shared : sc;
      const u32 nulls[3] = {kNullTextureSlot, kNullTexture3DSlot, kNullTextureCubeSlot};
      u32 dim = 0;
      for (u32 k = 0; k < 3; ++k)
        if ((gpu_sc.texture_indices[k][r] & ((1u << kResolutionScaleShift) - 1u)) != nulls[k])
          dim = k + 1;
      for (u32 k = 0; k < 3; ++k)
        put32(gpu_sc.texture_indices[k][r]);
      put32(gpu_sc.sampler_indices[r]);
      put32(sc.texture_indices[0][r]);
      put32(sc.texture_indices[1][r]);
      put32(sc.texture_indices[2][r]);
      put32(dim);
      CaptureTextureInfo info{};
      if (dim)
        info = CapTexture(gpu_sc.texture_indices[dim - 1][r]);
      // Bound through a slot no texture owns (a hand-over view, say): the texture the header names, or the resolve
      // destination of its page (found 5 / 6; flags 128 / 256 say a depth / colour hand-over).
      if (dim && !info.found && fetch.BasePage() && !(va && CaptureTextureByVaLocked(va, info) && info.found))
        CaptureTextureByPageLocked(fetch.BasePage(), info);
      if (info.found >= 5)
        findings += fmt::format(" VIEW{} t{}", (info.flags & 256u) ? "-colour" : (info.flags & 128u) ? "-depth" : "", r);
      d.insert(d.end(), (const u8 *)&info, (const u8 *)&info + sizeof(info));
      // The findings.
      const bool base = fetch.BasePage() != 0;
      if (!fetch.IsTexture() && base)
        findings += fmt::format(" TYPE0 t{}", r);
      if (!dim && base)
        findings += fmt::format(" TEXNULL t{}{}", r, va ? "" : " (no header)");
      if (header && base) {
        const TextureFetch hf = TextureFetch::FromHeader(header->Format);
        if (hf.BasePage() != fetch.BasePage() || hf.Format() != fetch.Format() || hf.dword[2] != fetch.dword[2])
          findings += fmt::format(" HDRDIFF t{}", r);
      }
      if (info.found && !(info.flags & 2u) && info.fresh_hash != info.content_hash)
        findings += fmt::format(" STALE{} t{}", (info.flags & 24u) ? "DYN" : "", r);  // dynamic / lock-driven apart
      if (info.found && info.desc[1] && base && (info.desc[1] & 0xFFFFF000u) != (fetch.dword[1] & 0xFFFFF000u))
        findings += fmt::format(" OTHERDATA t{}", r);
    }
    CapRecord("TEXS", uint32_t(d.size()));
    CapPut(d.data(), d.size());
  }

  if (!findings.empty())
    ++c.flagged;
  if (c.txt) {
    const HostSurface *c0 = targets.color_count ? targets.colors[0] : nullptr;
    std::fprintf(c.txt,
                 "%u: vs %016llX ps %016llX prim %u %s %u inst %u target %08X %ux%u fmt %d depth %08X key dc %08X "
                 "blend %08X mask %X alpha %u trim %X tex %X%s\n",
                 h.ordinal, (unsigned long long)h.vs_hash, (unsigned long long)h.ps_hash, h.primitive,
                 geometry.indexed ? "idx" : "vtx", geometry.indexed ? geometry.index_count : geometry.vertex_count,
                 geometry.instance_count, c0 ? c0->guest_va : 0, c0 ? c0->width : 0, c0 ? c0->height : 0,
                 c0 ? int(c0->format) : -1, h.depth_va, key.depth_control, key.blend_control[0], key.color_mask,
                 key.alpha_func, key.output_trim, mask, findings.c_str());
  }
}

} // namespace

bool DrawStateLocked(const u8 *device_state, const DrawCall &call, const ReplayConstants *replay) {
  FrameCaptureTick();  // wwe2k14 (2026-11-20, wwe2k14_frame_capture)
  drawprof::Mark(drawprof::kShaders);
  ++g_trace_draws;
  // wwe2k14 (2026-11-15, wwe2k14_run_emit): the previous completed chain draw's seq, for the bind hold; 0 until this
  // draw completes, so a draw that returns before its end (or any non-chain draw) breaks the run.
  [[maybe_unused]] const uint64_t emit_prev_seq = g_emit.seq;
  g_emit.seq = 0;
  // wwe2k14 (2026-11-15, wwe2k14_draw_merge; i-draw-merge.md): the previous completed chain draw's seq (as for the
  // emitter: 0 until this draw completes), the frame count and the A/B phase with its timer.
  [[maybe_unused]] const uint64_t merge_prev_seq = g_merge.seq;
  g_merge.seq = 0;
  [[maybe_unused]] bool merge_ab_off = false;
#if defined(PLUME_DEKO3D)
  MergeAbTimer merge_timer;
  const RunKeys &mrk = RunKeysLocked();
  if (mrk.draw_merge) {
    const uint64_t merge_frame = TextureFrameLocked();
    if (mrk.merge_ab)
      merge_ab_off = ((merge_frame / mrk.merge_ab) & 1) != 0;
    if (merge_frame != g_merge_frame) {
      g_merge_frame = merge_frame;
      MergeCount(kMergeFrames);
      if (mrk.merge_ab)
        MergeCount(merge_ab_off ? kMergeAbOffFrames : kMergeAbOnFrames);
    }
    if (mrk.merge_ab) {
      merge_timer.on = true;
      merge_timer.off_phase = merge_ab_off;
      merge_timer.t0 = std::chrono::steady_clock::now();
    }
  }
#endif
  auto &s = State();
  const GuestDevice device(device_state);
  if (!device.valid())
    return false;

  const u32 vs_va = device.U32(d3d::kDeviceOffsetVertexShader);
  auto *vs = FindShaderLocked(vs_va, RecordKind::VertexShader);
  const u32 declaration_va = device.U32(d3d::kDeviceOffsetVertexDeclaration);
  auto *ps = FindShaderLocked(device.U32(d3d::kDeviceOffsetPixelShader), RecordKind::PixelShader);
  // wwe2k14 (2026-11-06): with wwe2k14_bind_log, each distinct pixel and vertex shader pair once, with their guest
  // addresses, so a shader hash (deko3d GLSL, tint diagnostics) finds its [bind] lines (which name the address).
  // wwe2k14 (2026-11-15): the per-draw keys latched once (ReuseKeys), read here for the whole draw.
  const ReuseKeys &reuse_keys = ReuseKeysLocked();
  if (reuse_keys.bind_log && ps && vs) {
    static std::unordered_set<uint64_t> seen;
    if (seen.size() < 4096 && seen.insert(ps->hash ^ (vs->hash * 0x9E3779B97F4A7C15ull)).second)
      RGPU_WARN("[shaders] frame {} ps {:016X} at {:08X} vs {:016X} at {:08X}", TextureFrameLocked(), ps->hash,
                device.U32(d3d::kDeviceOffsetPixelShader), vs->hash, vs_va);
  }
  // Without a declaration set, the shader fetches as D3DVertexShader_Bind
  // bound it, or else as its own vfetches describe (bundle meshes).
  const VertexDeclarationRecord *declaration = nullptr;
  const u32 *shader_strides = nullptr;  // see GetStreamSource
  if (declaration_va) {
    if (declaration_va != g_last_declaration_va) {
      g_last_declaration =
          FindRecord<VertexDeclarationRecord>(declaration_va, RecordKind::VertexDeclaration);
      // sa2-nx: or one the game's own Direct3D created (shader.cpp).
      if (!g_last_declaration)
        g_last_declaration = const_cast<VertexDeclarationRecord *>(FindGuestDeclarationLocked(declaration_va));
      g_last_declaration_va = g_last_declaration ? declaration_va : 0;
    }
    declaration = g_last_declaration_va == declaration_va ? g_last_declaration : nullptr;
  } else if (vs && vs->bound_declaration) {
    declaration = vs->bound_declaration.get();
    shader_strides = vs->bound_strides;
  } else if (const VertexDeclarationRecord *fetch = vs ? ShaderFetchDeclarationLocked(*vs) : nullptr) {
    declaration = fetch;
    shader_strides = vs->fetch_strides;
  } else {
    declaration = &NoDeclaration();
  }
  // banjo-nx (2026-10-19, render-thread proposal 16): the records this draw reads next, fetched while the code between
  // runs (the shader entries' first lines, the declaration): first touches were most of the draw's sampled loads.
  // Adapt port 247 to WWE's direct draw path: unchanged shader entries were already
  // read by the preceding draw. This only skips cache hints; resource lookup is unchanged.
  static const void* last_prefetched_vs = nullptr;
  static const void* last_prefetched_ps = nullptr;
  if (vs && vs->entry != last_prefetched_vs) {
    if (vs->entry) {
      __builtin_prefetch(vs->entry);
      __builtin_prefetch(reinterpret_cast<const char*>(vs->entry) + 64);
    }
  }
  if (ps && ps->entry != last_prefetched_ps) {
    if (ps->entry) {
      __builtin_prefetch(ps->entry);
      __builtin_prefetch(reinterpret_cast<const char*>(ps->entry) + 64);
    }
  }
  last_prefetched_vs = vs ? vs->entry : nullptr;
  last_prefetched_ps = ps ? ps->entry : nullptr;
  if (declaration)
    __builtin_prefetch(declaration);
  if (!vs || !declaration) {
    wwe2k14::stats::NoteDropped(vs ? wwe2k14::stats::kDroppedNoDeclaration : wwe2k14::stats::kDroppedNoVertexShader);
    static uint32_t logged = 0;
    if (LogLimited(logged, 16)) {
      const u32 va = vs ? declaration_va : vs_va;
      const auto *words = GuestPtr<const be_u32>(va);
      RGPU_WARN("Draw dropped: {} {:08X} is not one the renderer knows (words {:08X} {:08X})",
                vs ? "vertex declaration" : "vertex shader", va, words ? u32(words[0]) : 0,
                words ? u32(words[1]) : 0);
    }
    return false;
  }
  // Earlier memexport results reach guest memory before this draw reads them
  // (WaitForExportsLocked may submit the list: before anything is recorded).
  drawprof::Mark(drawprof::kConstPrep);
  const FloatConstants vs_constants = DrawFloatConstants(device_state, replay, false);
  const FloatConstants ps_constants = DrawFloatConstants(device_state, replay, true);
  // wwe2k14 (2026-11-06, fighters): wwe2k14_const_dump_ps's draws, every distinct constant set once.
  if (ps && reuse_keys.const_dump) {  // wwe2k14 (2026-11-15): the list's guard only when a list is set
    static const std::vector<uint64_t> want = [] {
      std::vector<uint64_t> v;
      const std::string list = REXCVAR_GET(wwe2k14_const_dump_ps);
      for (size_t i = 0; i < list.size();) {
        const size_t j = std::min(list.find(',', i), list.size());
        if (j > i)
          v.push_back(std::strtoull(list.substr(i, j - i).c_str(), nullptr, 16));
        i = j + 1;
      }
      return v;
    }();
    if (!want.empty() && std::find(want.begin(), want.end(), ps->hash) != want.end()) {
      static std::unordered_map<uint64_t, std::unordered_set<uint64_t>> seen;
      auto dump = [](const FloatConstants &c) {
        std::string out;
        for (u32 r = 0; r < 256; ++r) {
          u32 w[4];
          std::memcpy(w, c.Register(r), 16);
          if (!(w[0] | w[1] | w[2] | w[3]))
            continue;
          float f[4];
          for (int i = 0; i < 4; ++i) {
            const u32 h = std::byteswap(w[i]);
            std::memcpy(&f[i], &h, 4);
          }
          out += fmt::format("c{}=({:g},{:g},{:g},{:g}) ", r, f[0], f[1], f[2], f[3]);
        }
        return out;
      };
      const std::string v = dump(vs_constants), p = dump(ps_constants);
      const uint64_t key = std::hash<std::string>{}(v) ^ (std::hash<std::string>{}(p) * 0x9E3779B97F4A7C15ull);
      WatchTexGpuPs(device.U32(d3d::kDeviceOffsetPixelShader));
      auto &set = seen[ps->hash];
      if (set.size() < 24 && set.insert(key).second)
        RGPU_INFO("[constfull] frame {} ps {:016X} vs {:016X} | vs {}| ps {}", TextureFrameLocked(), ps->hash, vs->hash, v,
                  p);
    }
  }
  // wwe2k14 (2026-11-06, white text): banjo_renut_diag_stream_dump_vs's draws log their VS c0-c5 and PS c0-c3 as the
  // host has them (byte-swapped floats): the constants the font shaders branch on, to compare across platforms.
  {
    const uint64_t want = reuse_keys.stream_dump_vs;  // wwe2k14 (2026-11-15): latched (was a static's guard a draw)
    static uint32_t const_logged = 0;
    if (want && vs->hash == want && const_logged < 64) {
      ++const_logged;
      auto regs = [](const FloatConstants &c, u32 n) {
        std::string out;
        for (u32 r = 0; r < n; ++r) {
          u32 w[4];
          std::memcpy(w, c.Register(r), 16);
          float f[4];
          for (int i = 0; i < 4; ++i) {
            const u32 h = std::byteswap(w[i]);
            std::memcpy(&f[i], &h, 4);
          }
          out += fmt::format("c{}=({:g},{:g},{:g},{:g}) ", r, f[0], f[1], f[2], f[3]);
        }
        return out;
      };
      RGPU_INFO("[constdump] frame {} vs {:016X} ps {:016X} | vs {}| ps {}", TextureFrameLocked(), vs->hash,
                ps ? ps->hash : 0ull, regs(vs_constants, 6), regs(ps_constants, 4));
    }
  }
  // banjo-nx (2026-10-19, render-thread proposal 4): the draw's memexport streams, gathered once here (they were
  // gathered for each pass of the loop below and again for the draw: the same constants each time).
  MemExportStream exports[kMaxMemExportStreams];
  u32 export_count = 0;
  GatherMemExportStreams(vs->entry, vs_constants, exports, export_count);
  if (ps)
    GatherMemExportStreams(ps->entry, ps_constants, exports, export_count);
  [[maybe_unused]] const u32 gathered_exports = export_count;  // wwe2k14_run_early (PrepareMemExportLocked may zero it)
  // Waiting for an older slot's results leaves the current slot's, which the
  // draw may need as well: another pass checks (none are left after it).
  while (AnyPendingExports()) {
    u32 slots = 0;
    const ExportRead read = DrawNeedsExportFlush(device, call, *vs, ps, *declaration,
                                                 shader_strides, exports, export_count, slots);
    if (read == ExportRead::None)
      break;
    static uint32_t wait_logged = 0;
    if (LogLimited(wait_logged)) {
      static constexpr const char *kReadNames[] = {"none",    "vertex stream", "vertex fetch", "indices",
                                                   "texture", "capacity"};
      RGPU_WARN("Draw waits for memexport results ({}; VS {:016X}, PS {:016X}{})",
                kReadNames[u32(read)], vs->hash, ps ? ps->hash : 0,
                (slots & (1u << s.frame)) ? ", this frame's: GPU round trip" : "");
    }
    WaitForExportsLocked(slots);
  }
  if (!Video::EnsureCommandListLocked())
    return false;
  drawprof::Mark(drawprof::kTargets);
  SyncBound(s);

  plume::RenderShader *host_vs = GetHostShader(vs);
  plume::RenderShader *host_ps = ps ? GetHostShader(ps) : nullptr;
  if (!host_vs || (ps && !host_ps))
    return false;  // missing from the shader cache (captured for the next build)

  // wwe2k14 (2026-11-15, wwe2k14_run_early; i-run-early.md): the run hit decided here, before the front half. A hit
  // (EarlyTestLocked) is a chain draw that every memo below and the run test would answer as the previous chain draw,
  // with inputs the test checks; it then takes that draw's targets (after wwe2k14_depth_unused), its pixel-shader
  // decision (banjo_gpu_depth_only), its viewport, its booleans and alpha test and every shared-constant line but line
  // 16 (they are what the pushed buffer holds), and its fetch mask (0) instead of deriving them. Still done per draw:
  // the texture memo's test (guest headers, epochs) with its transitions, the hand-over and fur checks, the geometry,
  // exported streams, float constants, the push of line 16, the key and pipeline memos and every bind. A hit due a
  // verify (wwe2k14_run_early_verify / _every) takes the full path and is compared with what the early path would have
  // used at each step (targets, pixel shader, texture mask, viewport and scissor, shared constants, run test).
  const ChainHint &chain = g_chain_hint;
  [[maybe_unused]] ShaderRecord *const ps_found = ps;  // before banjo_gpu_depth_only (g_early's)
  bool early = false, early_verify = false;
  [[maybe_unused]] bool early_storable = false;  // this draw pushed as a clean run draw (set in the push block)
  [[maybe_unused]] int early_ab_off = 0;
  // wwe2k14 (2026-11-15, wwe2k14_run_emit; i-run-emit.md): the emitter on for this draw, the widened test's delta
  // bits, and whether this draw's textures were filled on the early path (set at the texture memo).
  bool emit_now = false;
  [[maybe_unused]] u32 emit_delta = 0;
  [[maybe_unused]] bool early_filled = false, verify_filled = false;
  g_emit_dependent = false;
#if defined(PLUME_DEKO3D)
  const RunKeys &erk = RunKeysLocked();
  emit_now = erk.run_emit && !g_emit_disabled.load(std::memory_order_relaxed);
  if (erk.run_early && chain.seq && !g_early_disabled.load(std::memory_order_relaxed)) {
    early_ab_off = banjo::renut_gpu::g_ab_off.load(std::memory_order_relaxed);
    const u32 why = EarlyTestLocked(s, device_state, chain, reuse_keys, emit_now, vs, ps, declaration, shader_strides,
                                    call, export_count, early_ab_off, emit_delta);
    EarlyCount(why);
    if (why == kEarlyHit) {
      const uint64_t n = ++g_early_hits;
      early_verify = (erk.early_first && n <= erk.early_first) ||
                     (erk.early_every && n > erk.early_first && (n - erk.early_first) % erk.early_every == 0);
      if (emit_delta) {
        // wwe2k14 (2026-11-15, wwe2k14_run_emit): a hit only the widened test let through: counted, and verified on
        // the emitter's schedule (a difference turns the emitter off, not the early path).
        g_emit_dependent = true;
        EmitCount(kEmitDeltaHit);
        if (emit_delta & kDeltaTex)
          EmitCount(kEmitDeltaTex);
        if (emit_delta & kDeltaStreams)
          EmitCount(kEmitDeltaStreams);
        if (emit_delta & kDeltaTargets)
          EmitCount(kEmitDeltaTargets);
        if (emit_delta & kDeltaViewport)
          EmitCount(kEmitDeltaViewport);
        const uint64_t m = ++g_emit_draws;
        early_verify = (erk.emit_first && m <= erk.emit_first) ||
                       (erk.emit_every && m > erk.emit_first && (m - erk.emit_first) % erk.emit_every == 0);
        if (early_verify)
          EmitCount(kEmitVerified);
      }
      early = !early_verify;
      if (early_verify) {
        EarlyCount(kEarlyVerified);
        g_early_expect.targets = g_early.targets;
        g_early_expect.ps = g_early.ps_drawn;
        g_early_expect.texture_mask = g_early.texture_mask;
        g_early_expect.viewport = g_viewport_reuse.viewport;
        std::memcpy(&g_early_expect.sc, &g_bound.pushed_shared, sizeof(g_early_expect.sc));
      }
    }
  }
#endif

  // wwe2k14 (2026-11-15, wwe2k14_draw_merge; i-draw-merge.md): whether this draw is constants-only to the previous
  // chain draw (the run counts), and whether it may take that draw's geometry and streams (merge_take) or is a verify
  // run's draw (merge_check: everything made in full, then compared with what would have been taken).
  [[maybe_unused]] bool merge_cand = false, merge_take = false, merge_check = false;
#if defined(PLUME_DEKO3D)
  if (mrk.draw_merge) {
    merge_cand = chain.seq && merge_prev_seq && chain.seq == merge_prev_seq + 1 && g_sync_serial == g_merge.sync + 1 &&
                 !chain.changed[0] && !chain.changed[1] && vs == g_merge.vs && ps_found == g_merge.ps &&
                 declaration == g_merge.declaration;
    if (merge_cand && !SameCall(call, g_merge.call)) {
      MergeCount(kMergeCallDiffers);  // the same state, another index or vertex range
      merge_cand = false;
    }
    if (!merge_cand) {
      MergeCloseRun();
      g_merge_run_len = chain.seq ? 1u : 0u;  // this draw may head the next run
      g_merge_run_verify = false;
    } else {
      if (++g_merge_run_len == 2) {
        const uint64_t n = ++g_merge_runs;
        g_merge_run_verify = (mrk.merge_first && n <= mrk.merge_first) ||
                             (mrk.merge_every && n > mrk.merge_first && (n - mrk.merge_first) % mrk.merge_every == 0);
        if (g_merge_run_verify)
          MergeCount(kMergeVerified);
      }
      MergeCount(kMergeCandidates);
      // The cap: a run's draws in segments of merge_max from its first; a segment's first draw makes everything again.
      const bool cap_head = mrk.merge_max && (g_merge_run_len - 1) % mrk.merge_max == 0;
      if (g_merge_disabled.load(std::memory_order_relaxed)) {
        MergeCount(kMergeRefOff);
      } else if (merge_ab_off) {
        MergeCount(kMergeRefAb);
      } else if (cap_head) {
        MergeCount(kMergeRefCap);
      } else if (g_merge_run_verify) {
        merge_check = true;
        MergeCount(kMergeRefVerify);
      } else {
        merge_take = true;
      }
    }
  }
#endif

  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous chain draw's targets when the device's target words (bytes
  // 12816-12835) did not change, no target was built, retired or rebound since (the surface epoch), and the targets'
  // descriptor words (which GetHostSurfaceLocked reads in guest memory) are the same.
  const bool targets_reuse_on = reuse_keys.chain_reuse;  // wwe2k14 (2026-11-15): latched (ReuseKeys)
  const bool targets_verify = reuse_keys.chain_verify;
  // wwe2k14 (2026-11-11): wwe2k14_reuse_bytes and wwe2k14_reuse_stats (ReuseKeys, read at the top).
  // wwe2k14 (2026-11-11, wwe2k14_reuse_bytes): when the targets' chunk (12800-12863, with the index buffer and streams
  // 0-6) changed, the five words GatherTargets reads compared with the previous draw's (g_targets_reuse.va: render
  // targets 0-3 and the depth word, 12816-12835, the words that draw read or that matched them).
  const auto target_words_same = [&] {
    for (u32 i = 0; i <= d3d::kMaxRenderTargets; ++i)
      if (device.U32(d3d::kDeviceOffsetRenderTargets + i * 4) != g_targets_reuse.va[i])
        return false;
    return true;
  };
  static_assert(d3d::kDeviceOffsetDepthStencil == d3d::kDeviceOffsetRenderTargets + d3d::kMaxRenderTargets * 4);
  Targets targets;
  bool targets_reused = false;
  [[maybe_unused]] bool depth_dropped = false;  // wwe2k14_depth_unused took the depth target off (wwe2k14_run_early)
  if (early) {
    // wwe2k14 (2026-11-15, wwe2k14_run_early): the targets memo's hit (the early test made its tests: the seq, the
    // target words' chunk, the surface epoch, the descriptor words), as the previous draw drew them (wwe2k14_depth_unused
    // reads DepthControl, in the unchanged chunks, and those targets).
    targets = g_early.targets;
    targets_reused = true;
    depth_dropped = g_early.depth_dropped;
    g_targets_reuse.seq = chain.seq;  // its epoch and words are this draw's already
    if (reuse_keys.stats)
      CountReuse(kReuseTargets, true, false);
    if (depth_dropped)
      ++g_copy_fix_counts[0];
  } else {  // wwe2k14 (2026-11-15): the full path (not reindented)
  if (targets_reuse_on && chain.seq && chain.seq == g_targets_reuse.seq + 1 &&
      (!ChainChanged(chain, 12816, 12835) || (reuse_keys.bytes && target_words_same())) &&
      g_targets_reuse.epoch == SurfaceEpochLocked()) {
    targets_reused = true;
    for (u32 i = 0; targets_reused && i <= d3d::kMaxRenderTargets; ++i) {
      u32 words[3];
      SurfaceDescWords(g_targets_reuse.va[i], words);
      targets_reused = std::memcmp(words, g_targets_reuse.desc[i], sizeof(words)) == 0;
    }
  }
  if (reuse_keys.stats && targets_reuse_on && chain.seq)  // wwe2k14 (2026-11-11, wwe2k14_reuse_stats)
    CountReuse(kReuseTargets, targets_reused, targets_reused && ChainChanged(chain, 12816, 12835));
  if (targets_reused) {
    targets = g_targets_reuse.targets;
    if (targets_verify) {
      Targets made;
      if (!GatherTargets(device, made) || !SameTargets(made, targets)) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused targets differ from those gathered");
        targets = made;
      }
    }
  } else {
    if (!GatherTargets(device, targets)) {
      g_targets_reuse.seq = 0;
      return false;
    }
  }
  if (targets_reuse_on) {
    g_targets_reuse.seq = chain.seq;
    g_targets_reuse.epoch = SurfaceEpochLocked();
    if (!targets_reused) {
      for (u32 i = 0; i <= d3d::kMaxRenderTargets; ++i) {
        g_targets_reuse.va[i] = device.U32(i < d3d::kMaxRenderTargets ? d3d::kDeviceOffsetRenderTargets + i * 4
                                                                       : d3d::kDeviceOffsetDepthStencil);
        SurfaceDescWords(g_targets_reuse.va[i], g_targets_reuse.desc[i]);
      }
      g_targets_reuse.targets = targets;
    }
  }
  // wwe2k14 (2026-11-11, wwe2k14_depth_unused): no depth test (RB_DEPTHCONTROL bit 1) and no stencil (bit 0): the draw
  // neither reads nor writes its depth target, and binding it makes a handed-over depth resolve after all.
  // A disabled depth attachment still limits the host raster area to its size.
  // The manager material baker leaves the 1280x720 scene depth bound while
  // drawing a 2048x1024 atlas. Detach it for that size mismatch even when the
  // optional unused-depth optimization is off. Clears retain their attachments.
  const bool depth_too_small = targets.depth && targets.color_count &&
      (targets.depth->scale.Size(targets.depth->width) < targets.scale.Size(targets.width) ||
       targets.depth->scale.Size(targets.depth->height) < targets.scale.Size(targets.height));
  if (targets.depth && targets.color_count && (DepthUnusedOn() || depth_too_small) &&
      !(u32(device.dev().m_ControlPacket.DepthControl) & 3u)) {
    targets.depth = nullptr;
    depth_dropped = true;
    ++g_copy_fix_counts[0];
  }
  }  // wwe2k14 (2026-11-15): end of the full path's targets (wwe2k14_run_early)
  // wwe2k14 (2026-11-11, wwe2k14_depth_clear_take): the stencil of an image taken at a clear that kept the stencil.
  if (targets.depth && targets.depth->stencil_stale &&
      (u32(device.dev().m_ControlPacket.DepthControl) & 1u)) {
    static uint32_t logged = 0;
    if (logged++ < 8)
      RGPU_WARN("[taken-stencil] a draw tests the stencil of {:08X}, whose image was taken at a depth-only clear: "
                "the stencil it reads is not the game's (wwe2k14_depth_clear_take)", targets.depth->guest_va);
  }
  // wwe2k14 (2026-11-11, wwe2k14_overwrite_take_ps): a listed shader's unblended draw of every channel overwrites its
  // whole target: the textures holding the target's image take it (the target gets another) instead of a copy. Here,
  // before the draw's own textures are looked up (it reads the resolved colour).
  if (ps && targets.color_count == 1 && targets.colors[0]->handed && OverwritesTarget(ps->hash) &&
      (u32(device.dev().m_ControlPacket.BlendControl0) & 0x1FFF1FFF) == 0x00010001 &&
      (u32(device.dev().m_ValuesPacket.ColorMask) & 0xF) == 0xF) {
    ColourHandOverBeforeBindLocked(targets.colors[0], true);
    if (!(++g_copy_fix_counts[3] % 3600) || g_copy_fix_counts[3] == 60)
      RGPU_INFO("[copyfix] so far: {} draws without their unused depth target, {} depth-only clears bound alone, {} "
                "depth images taken at a clear that keeps the stencil, {} colour images taken at an overwriting draw",
                g_copy_fix_counts[0], g_copy_fix_counts[1], g_copy_fix_counts[2], g_copy_fix_counts[3]);
  }
  // banjo-nx (2026-10-20, NOT exact, banjo_renut_fur_shells = N > 1, the user's call): the fur family's meshes are drawn
  // once a shell, shell by shell (each shell draws every part of the body: RenderDoc of Ryujinx shows the same four
  // parts repeating); of each part's draws in a frame (the same shaders and index range) every Nth is drawn, the first
  // always (tools/nullps_shaders.txt: Banjo's fur and the dialogue portrait's).
  // banjo_renut_portrait_fur_shells: the same for draws into a target of 128 x 128 or less (the dialogue portrait,
  // 96 x 96: 21 shells there cost ~2.5 ms of the heaviest frames, mostly vertex work).
  const bool portrait = targets.width <= 128 && targets.height <= 128;
  if (const uint32_t every = portrait ? banjo::renut_gpu::PortraitFurShellEvery() : banjo::renut_gpu::FurShellEvery();
      every > 1 && ps) {
    const uint64_t h = ps->hash;
    if (h == 0x2F36770769087F99ull || h == 0xC92BA80672FB9774ull || h == 0xB3C10F3D80EF61E2ull ||
        h == 0xD40EBF0336F89333ull) {
      struct ShellPart {
        uint64_t frame = 0;
        const void *vs = nullptr, *ps = nullptr;
        u32 start_index = 0, start_vertex = 0, count = 0;
        i32 base_vertex = 0;
        bool indexed = false;
        bool portrait = false;
        u32 n = 0;
      };
      static ShellPart parts[64];
      const uint64_t frame = TextureFrameLocked();
      ShellPart *part = nullptr, *free_part = nullptr;
      for (ShellPart &p : parts) {
        if (p.frame != frame) {
          if (!free_part)
            free_part = &p;
          continue;
        }
        if (p.vs == vs && p.ps == ps && p.start_index == call.start_index && p.start_vertex == call.start_vertex &&
            p.count == call.count && p.base_vertex == call.base_vertex && p.indexed == call.indexed &&
            p.portrait == portrait) {
          part = &p;
          break;
        }
      }
      bool draw = true;
      if (part) {
        draw = ++part->n % every == 0;
      } else if (free_part) {
        *free_part = {frame, vs, ps, call.start_index, call.start_vertex, call.count, call.base_vertex, call.indexed,
                      portrait, 0};
      }
      banjo::renut_gpu::CountFurShell(draw);
      if (!draw)
        return true;
    }
  }

  // banjo-nx (banjo_gpu_depth_only): before anything of the pixel shader is set up.
  if (early) {
    // wwe2k14 (2026-11-15, wwe2k14_run_early): the previous draw's answer. DrawsWithoutPixelShader reads the depth
    // target (the same targets), the pixel shader's entry (the same), the colour mask and colour control (packets in the
    // unchanged chunks) and banjo_gpu_depth_only with its A/B half (the A/B half is the early test's).
    if (ps && !g_early.ps_drawn) {
      ps = nullptr;
      host_ps = nullptr;
      banjo::renut_gpu::CountDepthOnly();
    }
  } else if (ps && DrawsWithoutPixelShader(device, targets, *ps)) {
    ps = nullptr;
    host_ps = nullptr;
    banjo::renut_gpu::CountDepthOnly();
  }
  if (early_verify) {  // wwe2k14 (2026-11-15, wwe2k14_run_early_verify)
    if (!targets_reused)
      EarlyDifference("targets", "the targets memo missed", chain.seq, vs, ps);
    else if (!SameTargets(targets, g_early_expect.targets))
      EarlyDifference("targets", fmt::format("{} colour targets, depth {}", targets.color_count,
                                             targets.depth ? "bound" : "none"),
                      chain.seq, vs, ps);
    else if (ps != g_early_expect.ps)
      EarlyDifference("pixel shader", ps ? "kept" : "dropped (depth only)", chain.seq, vs, ps);
  }

  // Everything that records copies or barriers comes before the framebuffer.
  SharedConstants sc;
  // sa2-nx (2026-10-20, sa2_renut_shared_partial_clear): FillTextures writes all 128 texture and 32 sampler words (its
  // first loop, or the chain's copy of a previous draw's), so only what follows them is zeroed (848 of 1,360 bytes).
  drawprof::Mark(drawprof::kTextures);
  static_assert(offsetof(SharedConstants, booleans) == sizeof(sc.texture_indices) + sizeof(sc.sampler_indices));
  const bool partial_clear = reuse_keys.partial_clear;  // wwe2k14 (2026-11-15): latched (ReuseKeys)
  // wwe2k14 (2026-11-15, wwe2k14_run_early): the zeroing moved below the texture memo's test (which only reads), so an
  // early draw whose memo hits can skip it; the order of everything that writes 'sc' is unchanged.
  const u32 texture_mask =
      (vs->entry ? vs->entry->textureFetchMask : 0) | (ps && ps->entry ? ps->entry->textureFetchMask : 0);
  g_handover_targets = &targets;  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover)
  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous chain draw's texture and sampler words when FillTextures'
  // memo would answer every bound slot as it did then: the device's fetch constants and texture words unchanged
  // (bytes 1152-1775, 12920-13023), the same slots, frame, texture and depth epochs and depth target, and each bound
  // texture's header words the same. The memo hit's work is done again for each slot (its transitions and counters).
  // (TexturesReuse: at file scope since 2026-11-15, g_textures_reuse.)
  TexturesReuse &treuse = g_textures_reuse;
  // wwe2k14 (2026-11-11, wwe2k14_reuse_bytes): when the texture words' chunks (12864-13055, with the stream strides and
  // sources 7-15) changed, the 26 words (12920-13023) compared with the previous draw's as they are in the device.
  static_assert(d3d::kDeviceOffsetTextures == 12920 && d3d::kDeviceOffsetTextures + sizeof(treuse.words) == 13024);
  bool textures_reused =
      targets_reuse_on && chain.seq && chain.seq == treuse.seq + 1 && treuse.mask == texture_mask &&
      !ChainChanged(chain, 1152, 1775) &&
      (!ChainChanged(chain, 12920, 13023) ||
       (reuse_keys.bytes &&
        std::memcmp(device_state + d3d::kDeviceOffsetTextures, treuse.words, sizeof(treuse.words)) == 0)) &&
      treuse.frame == TextureFrameLocked() && treuse.epoch == g_texture_epoch && treuse.depth_epoch == g_depth_epoch &&
      treuse.depth == targets.depth;
  for (u32 r = 0; textures_reused && r < d3d::kTextureFetchSlots; ++r) {
    if (!(texture_mask & (1u << r)))
      continue;
    const u32 va = device.U32(d3d::kDeviceOffsetTextures + r * 4);
    const auto *header = va ? GuestPtr<const d3d::BaseTexture>(va) : nullptr;
    textures_reused = header && std::memcmp(treuse.header[r], &header->Format, sizeof(treuse.header[r])) == 0;
  }
  // wwe2k14 (2026-11-11, wwe2k14_reuse_bytes): a hit only the byte test found (the chunk changed, the words did not).
  const bool textures_by_bytes = textures_reused && reuse_keys.bytes && ChainChanged(chain, 12920, 13023);
  if (reuse_keys.stats && targets_reuse_on && chain.seq)  // wwe2k14 (2026-11-11, wwe2k14_reuse_stats)
    CountReuse(kReuseTextures, textures_reused, textures_by_bytes);
  // wwe2k14 (2026-11-15, wwe2k14_run_early_verify): a texture memo miss is no difference (the early path would drop
  // to the full path here, kEarlyDropped); the rest of this draw's compares are then left out.
  // wwe2k14 (2026-11-15, wwe2k14_run_emit): with the emitter the early path fills the textures as this full path does,
  // so the verify goes on (the shared constants compared from line 8 on; lines 0-7 are FillTextures' on both paths) and
  // the draw counts as the emitter's.
  if (early_verify && !textures_reused) {
    if (emit_now) {
      verify_filled = true;
      g_emit_dependent = true;
    } else {
      early_verify = false;
    }
  }
  if (early_verify && texture_mask != g_early_expect.texture_mask)
    EarlyDifference("texture mask", fmt::format("{:08X} vs {:08X}", texture_mask, g_early_expect.texture_mask),
                    chain.seq, vs, ps);
#if defined(PLUME_DEKO3D)
  // wwe2k14 (2026-11-15, wwe2k14_run_early): the early path goes on only while the texture memo hits (its words are
  // then the previous draw's, which the pushed buffer holds) and that draw's push is still the last one (nothing in
  // between pushes: PushSharedConstants is called from this function alone, and g_bound is reset only by SyncBound at
  // the top of a draw, clear or resolve). Otherwise everything from here on is derived (the targets and pixel-shader
  // decision taken above are the memos' answers either way).
  // wwe2k14 (2026-11-15, wwe2k14_run_emit): with the emitter a texture memo miss no longer drops the early path: the
  // textures are filled below (FillTextures writes all of lines 0-7, the push then compares them: they are not held);
  // nothing the early path took depends on them (the targets and pixel-shader decision come before the textures in the
  // full path too; the viewport, booleans, alpha test and run lines read none of their inputs).
  if (early && !((textures_reused || emit_now) && g_texture_push_seq + 1 == chain.seq &&
                 g_texture_push_count == g_shared_pushes && g_bound.pushed_shared_valid)) {
    early = false;
    EarlyCount(kEarlyDropped);
  }
  if (early && !textures_reused) {
    early_filled = true;
    g_emit_dependent = true;
    EmitCount(kEmitFilled);
  }
  if (early)
    EarlyCount(kEarlyTaken);
#endif
  if (early) {
    // wwe2k14 (2026-11-15, wwe2k14_run_early): only the lines this draw's push compares or later code reads: line 16
    // (tessellation[3] is set below) and line 8 (the booleans and alpha test the key memo and MakeKey read), from the
    // pushed buffer, which holds the previous draw's shared constants, equal to this draw's but for line 16's first
    // vertex (the early test; wwe2k14_run_early_verify compares them whole). Every other line is one the push skips
    // (texture lines held, fetch slots zero in both, the run lines). With the draw log, all of them (it prints them).
    constexpr size_t kLine = 64;
    const u8 *held = reinterpret_cast<const u8 *>(&g_bound.pushed_shared);
    u8 *out = reinterpret_cast<u8 *>(&sc);
    if (reuse_keys.draw_log) {
      std::memcpy(out, held, sizeof(sc));
    } else {
      std::memcpy(out + 8 * kLine, held + 8 * kLine, kLine);
      std::memcpy(out + 16 * kLine, held + 16 * kLine, kLine);
    }
  } else {
    if (partial_clear)
      std::memset(&sc.booleans, 0, sizeof(sc) - offsetof(SharedConstants, booleans));
    else
      std::memset(&sc, 0, sizeof(sc));
    sc.flt_max = std::numeric_limits<float>::max();  // banjo-nx: 0x7F7FFFFF, the clamps' bound (shader_common.h)
  }
  if (textures_reused) {
    if (textures_by_bytes) {
      // wwe2k14 (2026-11-11, wwe2k14_reuse_bytes): this draw ran FillTextures before (the chunk test missed), whose
      // header-by-base writes a resolve since the previous draw may have overwritten: they are made as it made them,
      // so the map is as before. Not for the chunk test's hits, which never made them. Every bound slot has a header
      // here (the test above), so no slot of this draw reads the map.
      for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
        if (!(texture_mask & (1u << r)))
          continue;
        const TextureFetch fetch = DeviceTextureFetch(device.dev(), r);
        if (fetch.IsTexture())
          NoteHeaderByBase(fetch.BasePage(), device.U32(d3d::kDeviceOffsetTextures + r * 4));
      }
    }
    for (u32 r = 0; !early && r < 32; ++r) {  // wwe2k14 (2026-11-15, wwe2k14_run_early): held lines (see above)
      sc.texture_indices[0][r] = treuse.indices[0][r];
      sc.texture_indices[1][r] = treuse.indices[1][r];
      sc.texture_indices[2][r] = treuse.indices[2][r];
      sc.sampler_indices[r] = treuse.samplers[r];
    }
    for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
      if (!(texture_mask & (1u << r)))
        continue;
      const BindEffects &fx = treuse.fx[r];
      for (HostTexture *tex : fx.transition)
        if (tex)
          TransitionTextureLocked(tex, plume::RenderTextureLayout::SHADER_READ);
      if (fx.handover_surface)
        TransitionSurfaceLocked(fx.handover_surface, plume::RenderTextureLayout::SHADER_READ);
      if (fx.handover_image)
        TransitionDepthImageLocked(*fx.handover_image, plume::RenderTextureLayout::SHADER_READ);
      if (fx.float_sampled)
        banjo::renut_gpu::CountDepthFloatSampled();
      if (fx.words_viewed)
        banjo::renut_gpu::CountDepthWords(true);
    }
    if (targets_verify) {
      SharedConstants made{};
      FillTextures(device, texture_mask, made);
      if (std::memcmp(made.texture_indices, sc.texture_indices, sizeof(sc.texture_indices)) != 0 ||
          std::memcmp(made.sampler_indices, sc.sampler_indices, sizeof(sc.sampler_indices)) != 0) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused texture words differ from those filled");
        std::memcpy(sc.texture_indices, made.texture_indices, sizeof(sc.texture_indices));
        std::memcpy(sc.sampler_indices, made.sampler_indices, sizeof(sc.sampler_indices));
      }
    }
  } else {
    bool all_memo = false;
    FillTextures(device, texture_mask, sc, targets_reuse_on ? treuse.fx : nullptr,
                 targets_reuse_on ? &all_memo : nullptr);
    if (targets_reuse_on) {
      // Kept for the next draw only when every slot is one the memo keys (a header), as it then answers them all.
      treuse.seq = all_memo ? chain.seq : 0;
      treuse.mask = texture_mask;
      treuse.frame = TextureFrameLocked();
      treuse.epoch = g_texture_epoch;
      treuse.depth_epoch = g_depth_epoch;
      treuse.depth = targets.depth;
      if (reuse_keys.bytes)  // wwe2k14 (2026-11-11, wwe2k14_reuse_bytes)
        std::memcpy(treuse.words, device_state + d3d::kDeviceOffsetTextures, sizeof(treuse.words));
      for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
        if (!(texture_mask & (1u << r)))
          continue;
        const u32 va = device.U32(d3d::kDeviceOffsetTextures + r * 4);
        const auto *header = va ? GuestPtr<const d3d::BaseTexture>(va) : nullptr;
        if (header)
          std::memcpy(treuse.header[r], &header->Format, sizeof(treuse.header[r]));
      }
      for (u32 r = 0; r < 32; ++r) {
        treuse.indices[0][r] = sc.texture_indices[0][r];
        treuse.indices[1][r] = sc.texture_indices[1][r];
        treuse.indices[2][r] = sc.texture_indices[2][r];
        treuse.samplers[r] = sc.sampler_indices[r];
      }
    }
  }
  if (textures_reused && targets_reuse_on)
    treuse.seq = chain.seq;
  g_handover_targets = nullptr;

  drawprof::Mark(drawprof::kViewport);
  const d3d::Device &dev = device.dev();
  ViewportState viewport;
  bool viewport_reused = false;
  if (early) {
    // wwe2k14 (2026-11-15, wwe2k14_run_early): the viewport memo's hit (the early test made its tests: the seq, the
    // packets' chunks, 0x29C0 and the predication's chunks, the tiles and the replay's predication; the targets are the
    // ones the memo stored). The booleans and the alpha test (bool constants, ColorControl, AlphaRef: unchanged chunks;
    // the same pixel shader decision and first target) and the viewport's shared constants are the held line 8 and the
    // run lines; no point list.
    viewport = g_viewport_reuse.viewport;
    viewport_reused = true;
    g_viewport_reuse.seq = chain.seq;  // every other field is this draw's already
    if (reuse_keys.stats)
      CountReuse(kReuseViewport, true, false);
  } else {  // wwe2k14 (2026-11-15): the full path (not reindented)
  const u8 *bools = reinterpret_cast<const u8 *>(&dev.m_Constants.VertexShaderB[0]);
  // banjo-nx (2026-10-19, render-thread proposal 22): SwapEndian(2, ...) (8in32) inline: eight byte swaps, vectorised.
  for (u32 i = 0; i < 8; ++i) {
    u32 word;
    std::memcpy(&word, bools + 4 * i, 4);
    sc.booleans[i] = __builtin_bswap32(word);
  }
  const u32 color_control = dev.m_ControlPacket.ColorControl;
  sc.alpha_test_func = (color_control & 8) ? (color_control & 7) : 7;
  sc.alpha_threshold = dev.m_ValuesPacket.AlphaRef;
  if (sc.alpha_test_func == 7 && ((color_control >> 4) & 1) && banjo::renut_gpu::AlphaToMaskTestOn()) {
    // banjo-nx (banjo_renut_alpha_to_mask_test, 2026-10-18): alpha to coverage on a single-sample target is an alpha
    // test at 0.5 (MakeKey leaves the pipeline's alpha to coverage off for it). NVIDIA GPUs dither alpha to coverage
    // without samples: the checker-patterned grass, fur and foliage edges of the console and Ryujinx runs.
    const HostSurface *first = targets.color_count ? targets.colors[0] : targets.depth;
    if (ps && first && first->samples == plume::RenderSampleCount::COUNT_1) {
      sc.alpha_test_func = 6;  // >=
      sc.alpha_threshold = 0.5f;
    }
  }
  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous chain draw's viewport when nothing ComputeViewport reads
  // changed: the window, values and control packets (bytes 10432-10599), the word at 0x29C0, the predication, the
  // targets' sizes and scale, the tiles and the replay's predication.
  // (viewport: declared above since 2026-11-15, wwe2k14_run_early.)
  // wwe2k14 (2026-11-11, wwe2k14_reuse_bytes): when the chunk of the word at 0x29C0 or of the predication (13056-13087,
  // with the pixel and vertex shader words) changed, the word itself compared with the previous draw's (stored below
  // at every draw, as the rest of g_viewport_reuse). ComputeViewport reads only those two words in those chunks.
  u32 word_29c0 = 0, device_predication = 0;
  if (reuse_keys.bytes) {
    std::memcpy(&word_29c0, device_state + 0x29C0, 4);
    std::memcpy(&device_predication, device_state + d3d::kDeviceOffsetPredication, 4);
  }
  const bool viewport_29c0_changed = ChainChanged(chain, 0x29C0, 0x29C3);
  const bool viewport_predication_changed =
      ChainChanged(chain, d3d::kDeviceOffsetPredication, d3d::kDeviceOffsetPredication + 3);
  viewport_reused =
      targets_reuse_on && chain.seq && chain.seq == g_viewport_reuse.seq + 1 && !ChainChanged(chain, 10432, 10599) &&
      (!viewport_29c0_changed || (reuse_keys.bytes && word_29c0 == g_viewport_reuse.word_29c0)) &&
      (!viewport_predication_changed ||
       (reuse_keys.bytes && device_predication == g_viewport_reuse.device_predication)) &&
      g_viewport_reuse.width == targets.width && g_viewport_reuse.height == targets.height &&
      g_viewport_reuse.guest_width == targets.guest_width && g_viewport_reuse.guest_height == targets.guest_height &&
      g_viewport_reuse.scale == targets.scale.code && g_viewport_reuse.tiles == g_tiles.size() &&
      g_viewport_reuse.predication == g_replay_predication;
  if (reuse_keys.stats && targets_reuse_on && chain.seq)  // wwe2k14 (2026-11-11, wwe2k14_reuse_stats)
    CountReuse(kReuseViewport, viewport_reused,
               viewport_reused && (viewport_29c0_changed || viewport_predication_changed));
  if (viewport_reused) {
    viewport = g_viewport_reuse.viewport;
    if (targets_verify) {
      const ViewportState made = ComputeViewport(device, targets);
      if (std::memcmp(&made, &viewport, sizeof(made)) != 0) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused viewport differs from the one computed");
        viewport = made;
      }
    }
  } else {
    viewport = ComputeViewport(device, targets);
  }
  if (targets_reuse_on) {
    g_viewport_reuse.seq = chain.seq;
    g_viewport_reuse.width = targets.width;
    g_viewport_reuse.height = targets.height;
    g_viewport_reuse.guest_width = targets.guest_width;
    g_viewport_reuse.guest_height = targets.guest_height;
    g_viewport_reuse.scale = targets.scale.code;
    g_viewport_reuse.tiles = g_tiles.size();
    g_viewport_reuse.predication = g_replay_predication;
    g_viewport_reuse.word_29c0 = word_29c0;  // wwe2k14 (2026-11-11, wwe2k14_reuse_bytes; 0 with the key off)
    g_viewport_reuse.device_predication = device_predication;
    g_viewport_reuse.viewport = viewport;
  }
  sc.screen_space = viewport.screen_space ? 1 : 0;
  std::memcpy(sc.screen_scale, viewport.screen_scale, sizeof(sc.screen_scale));
  std::memcpy(sc.screen_offset, viewport.screen_offset, sizeof(sc.screen_offset));
  sc.viewport_size[0] = viewport.guest_size[0];
  sc.viewport_size[1] = viewport.guest_size[1];
  sc.resolution_scale = targets.scale.Factor();
  std::memcpy(sc.pixel_origin, viewport.pixel_origin, sizeof(sc.pixel_origin));  // Renut upstream 574b488
  if (call.primitive == kPointList) {
    // PA_SU_POINT_SIZE: height 0-15, width 16-31, half the size in 12.4 fixed
    // point (SetRenderState_PointSize 0x8264C6C0 stores the size * 8);
    // PA_SU_POINT_MINMAX: minimum 0-15, maximum 16-31, the size in 12.4
    // (SetRenderState_PointSizeMin 0x8264C720 stores the minimum * 16).
    const auto *tessellator = reinterpret_cast<const be_u32 *>(dev.m_TessellatorPacket);
    const u32 point_size = tessellator[0], point_min_max = tessellator[1];
    sc.point_state[0] = float(point_size >> 16) / 8.0f;
    sc.point_state[1] = float(point_size & 0xFFFF) / 8.0f;
    // banjo-nx (2026-10-18, the depth of field's bokeh sprites): the minimum and maximum are radii in 12.4 as well, as
    // the hardware (and Xenia, the emulated renderer: point_vertex_diameter_min/max = value * 2 / 16) reads them; / 16
    // halved the largest sprites.
    const float minmax_scale = banjo::renut_gpu::PointMinMaxRadiusOn() ? 8.0f : 16.0f;
    sc.point_state[2] = float(point_min_max & 0xFFFF) / minmax_scale;
    sc.point_state[3] = float(point_min_max >> 16) / minmax_scale;
  }
  }  // wwe2k14 (2026-11-15): end of the full path's booleans, alpha test and viewport (wwe2k14_run_early)
  if (early_verify && !(viewport_reused && SameViewportState(viewport, g_early_expect.viewport)))
    EarlyDifference("viewport", viewport_reused ? "viewport or scissor differs" : "the viewport memo missed", chain.seq,
                    vs, ps);

  Geometry geometry;
  drawprof::Mark(drawprof::kGeometry);
  // wwe2k14 (2026-11-15, wwe2k14_draw_merge; i-draw-merge.md): a constants-only draw takes the previous draw's Geometry
  // when PrepareGeometry would answer the same: the same call (no tessellation, no UP data), the index buffer chunk
  // unchanged (no chunk changed), the index buffer object's words in guest memory the same, and the previous Geometry
  // made with no allocation of its own (the index cache's copy, proven in this flush interval by that draw so not
  // checked again, or a plain non-indexed range) in the same flush interval and stream cache frame (the cache's copies
  // are dropped or evicted only at a check, due once an interval, or at a frame's end). A verify run's draw prepares it
  // and compares.
  [[maybe_unused]] MergeGuestWords merge_words;
  [[maybe_unused]] bool merge_words_read = false;
  bool merge_geometry = false;
  if ((merge_take || merge_check) && g_merge.geometry_reusable && g_flush_serial == g_merge.flush &&
      g_stream_cache_frame == g_merge.stream_frame) {
    MergeReadGuestWords(device, call, g_merge.stream_mask, merge_words);
    merge_words_read = true;
    merge_geometry = SameGuestWords(merge_words, g_merge.words);
  }
  if ((merge_take || merge_check) && !merge_geometry)
    MergeCount(kMergeRefGeometry);
  if (merge_geometry && merge_take) {
    geometry = g_merge.geometry;
    MergeCount(kMergeGeoReused);
  } else if (call.tessellation ? !PrepareTessellation(device, call, geometry, sc.tessellation)
                               : !PrepareGeometry(device, call, geometry)) {
    return false;
  } else if (merge_geometry && merge_check && !SameGeometry(geometry, g_merge.geometry)) {
    MergeDifference("geometry",
                    fmt::format("index count {} vs {}, first vertex {} vs {}, range {} vs {}, reusable {}",
                                geometry.index_count, g_merge.geometry.index_count, geometry.first_vertex,
                                g_merge.geometry.first_vertex, geometry.vertex_range, g_merge.geometry.vertex_range,
                                geometry.reusable),
                    chain.seq, vs, ps);
  }
  // The host draws the vertex range in use from vertex 0 (indices rebased to
  // it in PrepareGeometry); the guest's r0.x is the vertex index itself.
  if (!call.tessellation)
    sc.tessellation[3] = geometry.first_vertex;
  GpuStreams gpu_streams;
  if (!ConvertExportedStreamsLocked(s, device, call, *vs, shader_strides, *declaration, geometry,
                                    gpu_streams)) {
    return false;
  }

  // wwe2k14 (2026-11-15, wwe2k14_run_early): an early draw's fetch mask is the previous draw's, 0: the memory fetch
  // mask is its vertex shader entry's (the same), and DescribeBoundFetches' mask depends only on that entry's inputs and
  // the declaration's elements (the same record; GetStreamSource only fills the entries of a mask bit's input), and with
  // mask 0 it writes nothing into 'sc'.
  const u32 fetch_mask = early ? 0u
                               : (vs->entry ? vs->entry->vertexFetchMemoryMask : 0) |
                                     DescribeBoundFetches(device, call, *vs, *declaration, shader_strides, sc);
  {
    const uint64_t want = reuse_keys.stream_dump_vs;  // wwe2k14 (2026-11-15): latched (ReuseKeys)
    g_dump_fetch = want && vs->hash == want;
  }
  drawprof::Mark(drawprof::kFetchConst);
  // wwe2k14 (2026-11-11, wwe2k14_fetch_alloc_skip, only with sa2_renut_fetch_data_unread): on deko3d a draw with fetch
  // mask 0 copies nothing and its fetch data's address and size are zeroed below, and deko3d binds no root descriptor
  // (fetch_alloc.ref is read only on D3D12): its allocation is not made. UploadVertexFetchData writes no fetch slot for
  // mask 0, and the two words it writes are the ones zeroed below.
#if defined(PLUME_DEKO3D)
  const bool fetch_alloc_skipped = reuse_keys.fetch_skip && IsDeko3D() && fetch_mask == 0;
#else
  constexpr bool fetch_alloc_skipped = false;
#endif
  UploadAllocation fetch_alloc;
  if (!fetch_alloc_skipped)
    fetch_alloc = UploadVertexFetchData(device, call, fetch_mask, sc);
  if (g_dump_fetch) {
    static uint32_t logged = 0;
    if (logged++ < 24)
      RGPU_INFO("[fetchdump] draw: mask {:08X} fetch data {:X} bytes {} prim {} count {} tess {}", fetch_mask,
                sc.vertex_fetch_data, sc.vertex_fetch_bytes, call.primitive, call.count, call.tessellation);
  }
  g_dump_fetch = false;
#if defined(PLUME_DEKO3D)
  // banjo-nx (deko3d renderer): the vertex shaders read the fetch data through a storage binding of its range alone,
  // indexed by the address's low word (shader_common.h, g_DkAddressWindow): the binding starts at the address rounded
  // down to 256 bytes, and the word becomes the offset from there. One binding over every buffer (runs 14-15) cost
  // Ryujinx ~12 s a frame: it brings a storage binding's whole range up to date with guest memory at each draw.
  // sa2-nx (2026-10-20, sa2_renut_fetch_data_unread): a draw whose shaders fetch nothing by address (fetch_mask 0:
  // the vertex shader's memory fetches and its bound fetches) never reads the fetch data's address or size: they stay
  // 0 instead of this draw's new allocation, so the shared constants' line with them does not change at every draw,
  // and no binding is made.
  const bool fetch_data_unread = reuse_keys.fetch_data_unread;  // wwe2k14 (2026-11-15): latched (ReuseKeys)
  if (IsDeko3D() && fetch_mask == 0 && fetch_data_unread) {
    sc.vertex_fetch_data = 0;
    sc.vertex_fetch_bytes = 0;
  } else if (IsDeko3D() && sc.vertex_fetch_data) {
    const uint64_t address = sc.vertex_fetch_data;
    const uint64_t base = address & ~uint64_t(0xFF);
    plume::Deko3DBindFetchData(s.command_list, base, u32(address - base) + sc.vertex_fetch_bytes);
    sc.vertex_fetch_data = address - base;
    // banjo-nx (2026-10-20): the 16-byte multiples tools/deko3d_glsl_opt.py's aw4 pass relies on.
    if (DiagCountsOn()) {  // sa2-nx (2026-10-20, sa2_renut_lean_diagnostics)
      u32 bits = u32(sc.vertex_fetch_data) | sc.vertex_fetch_bytes;
      for (u32 m = fetch_mask; m; m &= m - 1)
        bits |= sc.vertex_fetch_slots[64 + std::countr_zero(m)] & ~3u;
      banjo::renut_gpu::CountFetchAlignment((bits & 15u) == 0);
    }
  }
#endif
  static constexpr u32 kAllRegisters[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
  static constexpr u32 kNoRegisters[8] = {};
  const u32 *vs_used = vs->entry ? vs->entry->floatConstants : kAllRegisters;
  const u32 *ps_used = !ps ? kNoRegisters : ps->entry ? ps->entry->floatConstants : kAllRegisters;
  // banjo-nx (2026-10-19, banjo_deko3d_push_constants): pushed, except for draws point_sprite_gs expands (it reads
  // SharedConstants through its address).
#if defined(PLUME_DEKO3D)
  const bool pushed = IsDeko3D() && banjo::renut_gpu::PushConstantsOn() &&
                      !(call.primitive == kPointList && s.point_sprite_gs) && EnsurePushedBuffers();
#else
  constexpr bool pushed = false;
#endif
  if (early && !pushed) {
    // wwe2k14 (2026-11-15, wwe2k14_run_early): cannot happen (the early test requires deko3d, pushed constants, the
    // pushed buffers made and no point list): the uploads read the shared constants whole.
    EarlyWholeSharedConstants(sc, geometry.first_vertex);
    EarlyDifference("pushed", "an early draw not pushed", chain.seq, vs, ps);
    early = false;
  }
  UploadAllocation vs_alloc, ps_alloc;
  if (pushed) {
#if defined(PLUME_DEKO3D)
    plume::RenderCommandList *cmd = s.command_list;
    // wwe2k14 (2026-11-15, wwe2k14_draw_merge): a constants-only draw's pushed groups, for the 10 s line's histogram
    // (which constants differ from the previous draw: the per-instance data an instanced merge would need).
    uint64_t merge_vs_push = 0, merge_ps_push = 0;
    PushFloatConstants(cmd, vs_constants, vs_used, g_bound.pushed_vs, vs->entry, g_pushed_buffers.address,
                       merge_cand ? &merge_vs_push : nullptr);
    PushFloatConstants(cmd, ps_constants, ps_used, g_bound.pushed_ps, ps ? ps->entry : nullptr,
                       g_pushed_buffers.address + kPushedFloatStride, merge_cand ? &merge_ps_push : nullptr);
    if (merge_cand) {
      const int vs_groups = std::popcount(merge_vs_push);
      MergeCount(vs_groups == 0 ? kMergeVs0 : vs_groups == 1 ? kMergeVs1 : vs_groups < 4 ? kMergeVs2 : kMergeVs4);
      MergeCount(merge_ps_push ? kMergePs1 : kMergePs0);
    }
    // The replay's dirty masks were cleared for the pushed models: the ring uploads' tracking of them no longer holds.
    g_bound.vs_constants.replay = 0;
    g_bound.ps_constants.replay = 0;
    banjo::renut_gpu::CountPushedConstants(1, 2);
#endif
  } else {
    vs_alloc = UploadFloatConstants(vs_constants, vs_used, g_bound.vs_constants, vs->entry);
    ps_alloc = UploadFloatConstants(ps_constants, ps_used, g_bound.ps_constants, ps ? ps->entry : nullptr);
    // banjo-nx (2026-10-19): and the other way round: the uploads cleared the dirty masks the pushed models track.
    g_bound.pushed_vs.replay = 0;
    g_bound.pushed_ps.replay = 0;
  }
  u32 export_offsets[kMaxMemExportStreams] = {};
  if (export_count &&!PrepareMemExportLocked(s, exports, export_count, sc, export_offsets)) {
    export_count = 0;
    std::memset(sc.memexport_streams, 0, sizeof(sc.memexport_streams));
  }
  plume::RenderBuffer *memexport = MemExportBufferLocked(s);
  if (memexport && UsesVulkanBindings())  // banjo-nx: and deko3d
    sc.memexport_address = memexport->getDeviceAddress();
#if defined(PLUME_DEKO3D)
  // banjo-nx (deko3d renderer): the deko3d shaders write memexport through a binding of the buffer itself.
  if (memexport && IsDeko3D())
    plume::Deko3DBindMemExport(s.command_list, memexport);
#endif
  UploadAllocation sc_alloc;
  if (pushed) {
#if defined(PLUME_DEKO3D)
    // sa2-nx (2026-10-20, sa2_renut_chain_reuse): a chain draw whose texture words are the previous draw's, when that
    // draw pushed last (no push since, the same command list's buffer): its first 512 bytes are held already.
    // wwe2k14 (2026-11-15): at file scope (g_texture_push_seq / _count; were statics here), for wwe2k14_run_early.
    uint64_t &texture_push_seq = g_texture_push_seq, &texture_push_count = g_texture_push_count;
    const bool texture_lines_held = textures_reused && !targets_verify && chain.seq &&
                                    texture_push_seq + 1 == chain.seq && texture_push_count == g_shared_pushes &&
                                    g_bound.pushed_shared_valid;
    // sa2-nx (2026-10-20, sa2_renut_fetch_slots_skip): no fetches in this draw and none in the last push: both have
    // the fetch slots zero (sc is zeroed there; only UploadVertexFetchData writes them, for the fetch mask's bits).
    const bool fetch_slots_skip = reuse_keys.fetch_slots_skip;  // wwe2k14 (2026-11-15): latched (ReuseKeys)
    const bool fetch_slots_equal = fetch_slots_skip && fetch_mask == 0 && g_held_fetch_slots_zero &&
                                   g_bound.pushed_shared_valid;
    // wwe2k14 (2026-11-15, wwe2k14_run_fast): the run lines (kRunLines: 8, 15, 17-21) of a chain draw continuing the
    // previous one. They hold the previous chain draw's bytes when that draw pushed last (no push since, the buffer
    // valid: g_bound.pushed_shared is exactly its sc). This draw writes there, given the tests below, the same bytes:
    // - zeros where both draws wrote nothing after the memset (from byte 512 on): no fetches (fetch mask 0, so
    //   DescribeBoundFetches wrote no bound_fetch entry and UploadVertexFetchData no slot; the fetch data allocation
    //   skipped, so its address and size stay 0), no memexport windows (PrepareMemExportLocked writes only those),
    //   no point list (point_state), no tessellation (tessellation[0-2]); the previous draw's 'clean';
    // - the booleans (device 10112-10143), the alpha test (ColorControl, AlphaRef: packets 10432-10599; the pixel
    //   shader kept or not; the first target's samples): device chunks 10112-10599 unchanged, the same pixel shader
    //   presence, the targets reused (the previous chain draw's, through the same depth_unused test, DepthControl being
    //   in those chunks);
    // - screen_space, screen_scale/offset, viewport_size, pixel_origin: the viewport reused (the one the previous draw
    //   stored, before HeavyDrawLocked); resolution_scale: the same targets; flt_max: a constant;
    // - memexport_address: the same memexport buffer.
    // A chain draw's seq is unique, so the targets and viewport memos at chain.seq - 1 are that same draw's. Line 16
    // (tessellation[3], the first vertex) is always compared. Off with sa2_renut_chain_reuse_verify (which may replace
    // the reused targets, texture words or viewport by made ones).
    const RunKeys &rk = RunKeysLocked();
    const bool run_clean = call.primitive != kPointList && !call.tessellation && export_count == 0 && fetch_mask == 0 &&
                           fetch_alloc_skipped;
    const int run_ab_off = banjo::renut_gpu::g_ab_off.load(std::memory_order_relaxed);
    u32 run_lines = 0;
    bool run_hit = false;  // wwe2k14 (2026-11-15): the run test's answer, for wwe2k14_run_early_verify
    if (early) {
      // wwe2k14 (2026-11-15, wwe2k14_run_early): the early test made every test of the run test below (the push held,
      // clean draws, the same pixel shader presence, memexport buffer and A/B half, chunks 10112-10599 unchanged, the
      // targets and viewport memos' hits). The texture lines are held (the memo hit, the push held) and the fetch slots
      // zero in both: line 16 alone is compared. The run_fast verify is not run on it (its lines are the held ones
      // by construction; wwe2k14_run_early_verify checks this path).
      RunCount(kRunHit);
      run_lines = kRunLines;
      run_hit = true;
      // (wwe2k14_run_emit: a draw whose textures were filled has them compared, not held.)
      if ((!texture_lines_held && !early_filled) || !fetch_slots_equal || !run_clean) {  // cannot happen (early test)
        EarlyWholeSharedConstants(sc, geometry.first_vertex);
        EarlyDifference("push lines", fmt::format("texture lines held {}, fetch slots equal {}, clean {}",
                                                  texture_lines_held, fetch_slots_equal, run_clean),
                        chain.seq, vs, ps);
        run_lines = 0;
      }
    } else if (rk.run_fast && chain.seq && !g_run_disabled && !targets_verify) {
      const bool push_held =
          texture_push_seq + 1 == chain.seq && texture_push_count == g_shared_pushes && g_bound.pushed_shared_valid;
      u32 miss = kRunCounts;
      if (!push_held)
        miss = kRunMissPush;
      else if (!run_clean || !g_run_push.clean || g_run_push.ps != (ps != nullptr) ||
               g_run_push.memexport != static_cast<const void *>(memexport) || g_run_push.ab_off != run_ab_off)
        miss = kRunMissKind;
      else if (ChainChanged(chain, 10112, 10599))
        miss = kRunMissChunks;
      else if (!targets_reused)
        miss = kRunMissTargetsNew;
      else if (!viewport_reused)
        miss = kRunMissViewport;
      if (miss != kRunCounts) {
        RunCount(kRunMiss);
        RunCount(miss);
      } else {
        RunCount(kRunHit);
        run_lines = kRunLines;
        run_hit = true;
        const uint64_t n = ++g_run_draws;
        if ((rk.verify_first && n <= rk.verify_first) ||
            (rk.verify_every && n > rk.verify_first && (n - rk.verify_first) % rk.verify_every == 0)) {
          // The verify: the lines the run skips compared with what the buffer holds, before the push.
          RunCount(kRunVerified);
          const u8 *held = reinterpret_cast<const u8 *>(&g_bound.pushed_shared);
          const u8 *now = reinterpret_cast<const u8 *>(&sc);
          for (u32 line = 0; line < 32; ++line) {
            if (!((kRunLines >> line) & 1u))
              continue;
            const u32 at = line * 64;
            const u32 n_bytes = std::min<u32>(64, u32(sizeof(SharedConstants)) - at);
            if (std::memcmp(held + at, now + at, n_bytes) == 0)
              continue;
            u32 byte = 0;
            while (byte < n_bytes && held[at + byte] == now[at + byte])
              ++byte;
            RunCount(kRunDifferences);
            RGPU_WARN("[run_fast] DIFFERENCE: run draw {} (chain seq {}) shared constants line {} byte {} (offset "
                      "{}): held {:02X}, this draw {:02X} (VS {:016X} PS {:016X}); the run lines are off for the run "
                      "(wwe2k14_run_fast_verify)",
                      n, chain.seq, line, byte, at + byte, held[at + byte], now[at + byte], vs->hash,
                      ps ? ps->hash : 0ull);
            g_run_disabled = true;
            run_lines = 0;  // this draw compares them: its push is the full path's
            break;
          }
        }
      }
    }
    if (early_verify) {
      // wwe2k14 (2026-11-15, wwe2k14_run_early_verify): the full path's shared constants against the early path's (the
      // pushed buffer's bytes, with this draw's first vertex in tessellation[3]), and the run test's answer.
      // wwe2k14 (2026-11-15, wwe2k14_run_emit): a verify whose textures were filled (verify_filled) has its texture
      // lines compared by the push and FillTextures' on both paths: the compare starts at line 8.
      if (!run_hit || (!texture_lines_held && !verify_filled) || !fetch_slots_equal || !run_clean || fetch_mask != 0 ||
          gathered_exports != 0) {
        EarlyDifference("run test",
                        fmt::format("run hit {}, texture lines held {}, fetch slots equal {}, clean {}, fetch mask "
                                    "{:08X}, exports {}",
                                    run_hit, texture_lines_held, fetch_slots_equal, run_clean, fetch_mask,
                                    gathered_exports),
                        chain.seq, vs, ps);
      } else {
        constexpr u32 kTess3 = u32(offsetof(SharedConstants, tessellation)) + 12;
        static_assert(kTess3 + 4 <= sizeof(SharedConstants));
        const u8 *want = reinterpret_cast<const u8 *>(&g_early_expect.sc);
        const u8 *now = reinterpret_cast<const u8 *>(&sc);
        u32 at = verify_filled ? u32(sizeof(sc.texture_indices) + sizeof(sc.sampler_indices)) : 0u;
        while (at < u32(sizeof(SharedConstants)) && (want[at] == now[at] || (at >= kTess3 && at < kTess3 + 4)))
          ++at;
        if (at < u32(sizeof(SharedConstants)))
          EarlyDifference("shared constants",
                          fmt::format("line {} byte {} (offset {}): early {:02X}, full path {:02X}", at / 64, at % 64,
                                      at, want[at], now[at]),
                          chain.seq, vs, ps);
      }
    }
    PushSharedConstants(s.command_list, sc,
                        (texture_lines_held ? kTextureLines : 0u) | (fetch_slots_equal ? kFetchSlotLines : 0u) |
                            run_lines);
    // wwe2k14 (2026-11-15, wwe2k14_run_early): an early draw stores the A/B half its test read (the one its taken
    // state was derived under), so a change during the draw makes the next draw miss.
    if (rk.run_fast)
      g_run_push = {run_clean, ps != nullptr, static_cast<const void *>(memexport), early ? early_ab_off : run_ab_off};
    g_held_fetch_slots_zero = fetch_mask == 0;  // the buffer holds this draw's now
    texture_push_seq = chain.seq;
    texture_push_count = g_shared_pushes;
    early_storable = run_clean;  // wwe2k14 (2026-11-15, wwe2k14_run_early): a clean pushed draw the next may take
#endif
    // The 10 s line's draw count is the uploads plus the reuses: a pushed draw counts as an upload (package 35 logged
    // about 2,800 draws where there were 250,000).
    banjo::renut_gpu::CountSharedConstants(false);
  } else if (g_bound.shared_valid && banjo::renut_gpu::SharedDedupeOn() &&
      std::memcmp(&g_bound.shared_bytes, &sc, sizeof(sc)) == 0) {
    sc_alloc = g_bound.shared_alloc;  // banjo-nx: the same bytes are in this list's last upload
    banjo::renut_gpu::CountSharedConstants(true);
  } else {
    sc_alloc = Video::UploadsLocked().Upload(&sc, sizeof(sc), 256);
    if (sc_alloc) {
      g_bound.shared_alloc = sc_alloc;
      std::memcpy(&g_bound.shared_bytes, &sc, sizeof(sc));
      g_bound.shared_valid = true;
    }
    banjo::renut_gpu::CountSharedConstants(false);
  }
  if ((!fetch_alloc && !fetch_alloc_skipped) || (!pushed && (!vs_alloc || !ps_alloc || !sc_alloc)) || !memexport)
    return false;

  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): a chain draw takes the previous draw's key when nothing MakeKey reads
  // changed: the device's bool constants and render state packets (bytes 10112-10599: VertexShaderB / PixelShaderB,
  // the clip planes, the destination, window, values and control packets), the shaders' cache entries, the
  // declaration's layout, the primitive, the instancing, the alpha test, the targets (their surfaces and the surface
  // epoch, which every target built, retired or rebound bumps) and the in-run A/B half.
  // (KeyReuse: at file scope since 2026-11-15, g_key_reuse, for wwe2k14_run_early's test. On an early draw this block
  // runs as for any draw: its inputs are the taken targets, pixel shader and the held line 8's booleans and alpha test.)
  KeyReuse &reuse = g_key_reuse;
  drawprof::Mark(drawprof::kPipeline);
  const bool reuse_on = reuse_keys.chain_reuse;  // wwe2k14 (2026-11-15): latched (ReuseKeys)
  const bool reuse_verify = reuse_keys.chain_verify;
  const bool draw_run = reuse_keys.draw_run;
  const ChainHint &hint = chain;
  const ShaderCacheEntry *const ps_entry = ps ? ps->entry : nullptr;
  const int ab_off = banjo::renut_gpu::g_ab_off.load(std::memory_order_relaxed);
  const uint64_t surface_epoch = SurfaceEpochLocked();
  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous draw's pipeline for its key again when no lookup was made
  // since and no prebuilt pipeline came in (PipelineLookupsLocked): GetPipelineLocked would answer the same.
  // (wwe2k14 2026-11-15: declared here, before the run emitter's test, instead of after the key; same object.)
  struct PipelineReuse {
    uint64_t seq = 0, lookups = 0, epoch = 0;
    plume::RenderPipeline *pipeline = nullptr;
  };
  static PipelineReuse preuse;
  plume::RenderPipeline *pipeline = nullptr;
  // The prebuild epoch read once, before the test and the lookup (found by banjo-nx's verify run): a prebuild worker
  // finishing a specialised pipeline between this draw's lookup (which returned the generic one) and a later read
  // would put its bump into the stored epoch, and the next draw would reuse the generic pipeline.
  const uint64_t prebuild_epoch = PrebuildEpochLocked();
  PipelineKey key;
  // wwe2k14 (2026-11-15, wwe2k14_run_emit; i-run-emit.md): an early draw's key and pipeline taken in one test: exactly
  // the key memo's test below (its chunk test is the early test's: chunks 10112-10599 unchanged, so the byte compare is
  // never needed) and the pipeline memo's, without verify; a hit takes the same key and pipeline the full block would
  // and stores only the seqs (every other stored field equals what it would store, by the test). The counts the full
  // block keeps for a hit are kept. A draw due an emitter verify runs the full block and compares (emit_check).
  bool emit_pipe = false;
  [[maybe_unused]] bool emit_check = false;  // this draw's emitter verify (pipeline here, bind hold below)
  PipelineKey emit_expect_key;  // what the emitter would have taken (written and read on emit_check draws only)
  const plume::RenderPipeline *emit_expect_pipeline = nullptr;
#if defined(PLUME_DEKO3D)
  if (early && emit_now) {
    emit_pipe = reuse_on && !reuse_verify && hint.seq && hint.seq == reuse.seq + 1 && reuse.vs_entry == vs->entry &&
                reuse.ps_entry == ps_entry && reuse.layout_hash == declaration->layout_hash &&
                reuse.primitive == call.primitive && reuse.per_instance == geometry.per_instance &&
                reuse.alpha_test_func == sc.alpha_test_func && reuse.color_count == targets.color_count &&
                reuse.depth == targets.depth && reuse.surface_epoch == surface_epoch && reuse.ab_off == ab_off &&
                !((hint.changed[0] & kEmitChunkMask.w[0]) | (hint.changed[1] & kEmitChunkMask.w[1])) &&
                preuse.pipeline && preuse.seq + 1 == hint.seq && preuse.lookups == PipelineLookupsLocked() &&
                preuse.epoch == prebuild_epoch;
    for (u32 i = 0; emit_pipe && i < targets.color_count; ++i)
      emit_pipe = reuse.colors[i] == targets.colors[i];
    if (!emit_pipe) {
      EmitCount(kEmitRefPipeMemo);
    } else {
      const uint64_t m = ++g_emit_draws;
      emit_check = (erk.emit_first && m <= erk.emit_first) ||
                   (erk.emit_every && m > erk.emit_first && (m - erk.emit_first) % erk.emit_every == 0);
      if (emit_check) {
        EmitCount(kEmitVerified);
        emit_expect_key = reuse.key;
        emit_expect_pipeline = preuse.pipeline;
      }
    }
  }
#endif
  const bool emit_pipe_take = emit_pipe && !emit_check;
  if (emit_pipe_take) {
    key = reuse.key;
    pipeline = preuse.pipeline;
    reuse.seq = hint.seq;
    preuse.seq = hint.seq;
    EmitCount(kEmitPipe);
    if (reuse_keys.stats) {  // as the full block counts a hit
      CountReuse(kReuseKey, true);
      CountReuse(kReusePipeline, true);
    }
    if (draw_run)
      g_draw_run_counts[0].fetch_add(1, std::memory_order_relaxed);
  } else {  // wwe2k14 (2026-11-15): the full key and pipeline block (not reindented)
  const bool key_chunks_changed = reuse_on && hint.seq && ChainChanged(hint, 10112, 10599);
  bool reused = reuse_on && hint.seq && hint.seq == reuse.seq + 1 &&
                (!key_chunks_changed ||
                 (draw_run && std::memcmp(device_state + 10112, reuse.state_bytes, sizeof(reuse.state_bytes)) == 0)) &&
                reuse.vs_entry == vs->entry && reuse.ps_entry == ps_entry &&
                reuse.layout_hash == declaration->layout_hash && reuse.primitive == call.primitive &&
                reuse.per_instance == geometry.per_instance && reuse.alpha_test_func == sc.alpha_test_func &&
                reuse.color_count == targets.color_count && reuse.depth == targets.depth &&
                reuse.surface_epoch == surface_epoch && reuse.ab_off == ab_off;
  for (u32 i = 0; reused && i < targets.color_count; ++i)
    reused = reuse.colors[i] == targets.colors[i];
  if (reuse_keys.stats && reuse_on && hint.seq)  // wwe2k14 (2026-11-11, wwe2k14_reuse_stats)
    CountReuse(kReuseKey, reused);
  if (reuse_on && hint.seq && !reused)  // wwe2k14 (2026-11-14): wwe2k14_spike_ms (cumulative)
    ::wwe2k14::stageprof::SpikeCount(::wwe2k14::stageprof::kSpChainMiss);
  if (draw_run && hint.seq) {  // wwe2k14 (2026-11-14): the draw run's hit rate, on the 10 s line
    g_draw_run_counts[!reused ? 2 : key_chunks_changed ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
    if (!reused) {
      // The miss's first failing test, in the order of the test above (a count only: nothing here decides the key).
      // A chunk named changed here differs in its bytes already: the game thread's capture compares every marked
      // chunk with its shadow (or, with sa2_renut_marks_copy, DeviceForDraw does), so miss_state is real change.
      u32 why;
      if (hint.seq != reuse.seq + 1)
        why = kRunMissSeq;
      else if (key_chunks_changed &&
               std::memcmp(device_state + 10112, reuse.state_bytes, sizeof(reuse.state_bytes)) != 0)
        why = kRunMissState;
      else if (reuse.vs_entry != vs->entry || reuse.ps_entry != ps_entry)
        why = kRunMissShader;
      else if (reuse.layout_hash != declaration->layout_hash || reuse.primitive != call.primitive ||
               reuse.per_instance != geometry.per_instance || reuse.alpha_test_func != sc.alpha_test_func)
        why = kRunMissLayout;
      else if (reuse.ab_off != ab_off)
        why = kRunMissAb;
      else
        why = kRunMissTargets;  // colour count, depth, a colour surface or the surface epoch
      g_draw_run_counts[3 + why].fetch_add(1, std::memory_order_relaxed);
    }
  }
  // (PipelineKey key: declared above since 2026-11-15, wwe2k14_run_emit.)
  if (reused) {
    key = reuse.key;
    if (reuse_verify) {
      const PipelineKey made = MakeKey(device, vs, ps, declaration, targets, call.primitive, geometry.per_instance,
                                       sc.booleans, sc.alpha_test_func);
      if (std::memcmp(&made, &key, sizeof(key)) != 0) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused pipeline key differs from the one made (VS {:016X})",
                    vs->hash);
        key = made;
      }
    }
  } else {
    key = MakeKey(device, vs, ps, declaration, targets, call.primitive, geometry.per_instance, sc.booleans,
                  sc.alpha_test_func);
  }
  if (reuse_on) {
    reuse.seq = hint.seq;
    reuse.vs_entry = vs->entry;
    reuse.ps_entry = ps_entry;
    reuse.layout_hash = declaration->layout_hash;
    reuse.surface_epoch = surface_epoch;
    reuse.primitive = call.primitive;
    reuse.alpha_test_func = sc.alpha_test_func;
    reuse.color_count = targets.color_count;
    reuse.per_instance = geometry.per_instance;
    reuse.ab_off = ab_off;
    for (u32 i = 0; i < d3d::kMaxRenderTargets; ++i)
      reuse.colors[i] = i < targets.color_count ? targets.colors[i] : nullptr;
    reuse.depth = targets.depth;
    if (!reused) {
      reuse.key = key;
      if (draw_run)
        std::memcpy(reuse.state_bytes, device_state + 10112, sizeof(reuse.state_bytes));
    }
  }
  // (PipelineReuse, preuse, pipeline and prebuild_epoch: declared above since 2026-11-15, wwe2k14_run_emit.)
  const bool pipeline_reused = reused && preuse.pipeline && preuse.seq + 1 == hint.seq &&
                               preuse.lookups == PipelineLookupsLocked() && preuse.epoch == prebuild_epoch;
  if (reuse_keys.stats && reuse_on && hint.seq)  // wwe2k14 (2026-11-11, wwe2k14_reuse_stats)
    CountReuse(kReusePipeline, pipeline_reused);
  if (pipeline_reused) {
    pipeline = preuse.pipeline;
    if (reuse_verify) {
      plume::RenderPipeline *made = GetPipelineLocked(key, {host_vs, host_ps, &declaration->layout});
      if (made != pipeline) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused pipeline differs from the one looked up");
        pipeline = made;
      }
    }
  } else {
    pipeline = GetPipelineLocked(key, {host_vs, host_ps, &declaration->layout});
  }
  if (reuse_on)
    preuse = {hint.seq, PipelineLookupsLocked(), prebuild_epoch, pipeline};
  }  // wwe2k14 (2026-11-15): end of the full key and pipeline block (wwe2k14_run_emit)
  if (emit_check) {  // wwe2k14 (2026-11-15, wwe2k14_run_emit_verify): the full block's answer against the emitter's
    if (std::memcmp(&key, &emit_expect_key, sizeof(key)) != 0)
      EmitDifference("pipeline key", "the key made or reused differs from the memo's", chain.seq, vs, ps);
    else if (pipeline != emit_expect_pipeline)
      EmitDifference("pipeline", "the pipeline looked up or reused differs from the memo's", chain.seq, vs, ps);
  }
  // (sa2-nx's draw kind census below: moved after the pipeline block on 2026-11-15, wwe2k14_run_emit, so an emitted
  // draw counts too; it reads only the key, the shaders and the alpha test.)
  if (DiagCountsOn()) {  // sa2-nx (2026-10-20, sa2_renut_lean_diagnostics)
    // banjo-nx (package 28, a census): draws that write no colour, nothing at all, or part of a target's channels.
    const u32 used_mask = key.color_count ? key.color_mask & ((1u << (4 * key.color_count)) - 1u) : 0u;
    const bool no_colour = used_mask == 0;
    const u32 dc = key.depth_control;
    const bool depth = key.depth_format != plume::RenderFormat::UNKNOWN;
    const bool depth_writes = depth && (dc & 2) && (dc & 4);
    const u32 stencil_write_mask = (key.stencil_ref_mask >> 16) & 0xFF;
    const bool stencil_ops = ((dc >> 11) & 0x1FF) != 0 || ((dc >> 20) & 0x1FF) != 0;
    const bool stencil_writes = depth && (dc & 1) && stencil_write_mask && stencil_ops;
    bool partial = false;
    for (u32 i = 0; i < key.color_count; ++i) {
      const u32 m = (key.color_mask >> (4 * i)) & 0xF;
      partial |= m != 0 && m != 0xF;
    }
    const bool exports = (vs->entry && vs->entry->memExportConstants[0]) || (ps && ps->entry && ps->entry->memExportConstants[0]);
    banjo::renut_gpu::CountDrawKind(no_colour && depth, no_colour && depth && sc.alpha_test_func == 7 &&
                                    !key.alpha_to_coverage && ps != nullptr,
                                    no_colour && !depth_writes && !stencil_writes && !exports, partial);
  }
  // wwe2k14_linear_trace: the whole state of each distinct draw that samples a traced texture (a line of menu text).
  if (u32 traced_slot = 0, traced_page = TracedDrawPageLocked(&traced_slot); traced_page) {
    static std::unordered_set<uint64_t> seen;
    uint64_t h = 0xcbf29ce484222325ull ^ traced_page;
    const auto *kb = reinterpret_cast<const uint8_t *>(&key);
    for (size_t i = 0; i < sizeof(key); ++i)
      h = (h ^ kb[i]) * 0x100000001B3ull;
    if (seen.insert(h).second && LinearTraceLineLocked()) {
      RGPU_WARN("[linear-draw] frame {} page {:05X} slot {}/{} | VS {:016X} PS {:016X} | prim {} colors {} fmt {} "
                "depth fmt {} samples {} | blend {:08X} mask {:08X} depthctl {:08X} mode {:08X} a2c {} | alpha "
                "test {} key func {} | blend skip {} trim {:08X} | rect {} sprite {} | bools {:08X}{:08X} / {:08X}{:08X} "
                "| pipeline {}",
                TextureFrameLocked(), traced_page, traced_slot & 0xFF, traced_slot >> 8, vs->hash, ps ? ps->hash : 0,
                int(key.topology), key.color_count, int(key.color_formats[0]), int(key.depth_format), key.samples,
                key.blend_control[0], key.color_mask, key.depth_control, key.mode_control, key.alpha_to_coverage,
                sc.alpha_test_func, key.alpha_func, key.blend_skip, key.output_trim, key.rectangle_list,
                key.point_sprite, key.bool_mask[4], key.bool_mask[0], key.bool_values[4], key.bool_values[0],
                pipeline != nullptr);
    }
  }
  drawprof::Mark(drawprof::kBind);
  // wwe2k14 (2026-11-15, wwe2k14_run_emit; i-run-emit.md): the bind hold. An early draw (its targets, viewport and pixel
  // shader the previous chain draw's) skips BindTargets, the layout and pipeline binds and the uniform binds when each
  // of them would record nothing and change no tracked state, read from the very state their own filters read: the
  // same list (plume's uniform tracking is per list), no clear, resolve or read-back since the previous chain draw
  // completed (SyncBound's count), that draw completed (g_emit.seq), the layout set and this pipeline bound, the
  // framebuffer bound the one that draw's BindTargets bound with the surface and framebuffer epochs then (so
  // BindTargets' framebuffer memo answers it with no lookup), no held strip clears, no handed-over target, every target
  // in its write layout (no barrier), no GPU profile mark due, and the pushed uniform buffers at the same address with
  // the shared words set, no constant set bound and no push constant due (banjo_renut_push_point_only, no point
  // sprite). A clear, resolve, copy or memexport finish in between changes one of these (SyncBound, or g_bound's
  // framebuffer/pipeline set to null) and breaks the run. Kept per draw: HeavyDrawLocked, SetViewport (HeavyDrawLocked
  // may scale the viewport; SetViewport filters), the blend constant (filtered), the streams and the draw.
  bool emit_bind = false;
  struct EmitBindSnap {
    const plume::RenderFramebuffer *framebuffer = nullptr;
    const plume::RenderPipeline *pipeline = nullptr;
    bool layout = false, shared_words_set = false;
    const plume::RenderDescriptorSet *constant_sets[3] = {};
    plume::RenderTextureLayout layouts[d3d::kMaxRenderTargets + 1] = {};
    uint64_t surface_epoch = 0, framebuffer_epoch = 0;
  };
  [[maybe_unused]] EmitBindSnap emit_before;
  [[maybe_unused]] bool emit_bind_check = false;
  const auto emit_snap = [&](EmitBindSnap &out) {
    out.framebuffer = g_bound.framebuffer;
    out.pipeline = g_bound.pipeline;
    out.layout = g_bound.layout;
    out.shared_words_set = g_bound.shared_words_set;
    for (u32 i = 0; i < 3; ++i)
      out.constant_sets[i] = g_bound.constant_sets[i];
    for (u32 i = 0; i < targets.color_count; ++i)
      out.layouts[i] = targets.colors[i] ? targets.colors[i]->layout : plume::RenderTextureLayout::UNKNOWN;
    if (targets.depth)
      out.layouts[d3d::kMaxRenderTargets] = targets.depth->layout;
    out.surface_epoch = SurfaceEpochLocked();
    out.framebuffer_epoch = FramebufferEpochLocked();
  };
#if defined(PLUME_DEKO3D)
  if (early && emit_now && pipeline) {
    u32 ref = kEmitCounts;
    if (!emit_prev_seq || emit_prev_seq + 1 != chain.seq) {
      ref = kEmitRefSeq;
    } else if (g_emit.generation != s.list_generation) {
      ref = kEmitRefList;
    } else if (g_sync_serial != g_emit.sync + 1) {
      ref = kEmitRefOps;
    } else if (!g_bound.layout || g_bound.pipeline != pipeline) {
      ref = kEmitRefPipeline;
    } else if (!g_bound.framebuffer || g_bound.framebuffer != g_emit.framebuffer ||
               SurfaceEpochLocked() != g_emit.surface_epoch || FramebufferEpochLocked() != g_emit.framebuffer_epoch) {
      ref = kEmitRefFramebuffer;
    } else {
      bool surfaces = g_strip_clears.empty() && !gpu_profile::Timed() &&
                      (!targets.depth ||
                       (!targets.depth->handed && targets.depth->layout == plume::RenderTextureLayout::DEPTH_WRITE));
      for (u32 i = 0; surfaces && i < targets.color_count; ++i)
        surfaces = targets.colors[i] && !targets.colors[i]->handed &&
                   targets.colors[i]->layout == plume::RenderTextureLayout::COLOR_WRITE;
      if (!surfaces) {
        ref = kEmitRefSurfaces;
      } else if (!UsesVulkanBindings() || !pushed || key.point_sprite || !banjo::renut_gpu::PushPointOnly() ||
                 !g_bound.shared_words_set || g_bound.constant_sets[0] || g_bound.constant_sets[1] ||
                 g_bound.constant_sets[2] || !g_pushed_buffers.address ||
                 g_pushed_buffers.address != g_emit.pushed_address) {
        ref = kEmitRefUniforms;
      }
    }
    if (ref != kEmitCounts) {
      EmitCount(ref);
    } else {
      if (!emit_pipe) {  // the verify schedule's draw (the pipeline test counted it otherwise)
        const uint64_t m = ++g_emit_draws;
        emit_check = (erk.emit_first && m <= erk.emit_first) ||
                     (erk.emit_every && m > erk.emit_first && (m - erk.emit_first) % erk.emit_every == 0);
        if (emit_check)
          EmitCount(kEmitVerified);
      }
      emit_bind = !emit_check;
      emit_bind_check = emit_check;
      if (emit_bind_check)
        emit_snap(emit_before);
      if (emit_bind) {
        EmitCount(kEmitBound);
        if (early_filled)
          EmitCount(kEmitClassTextures);
        if (emit_delta & kDeltaStreams)
          EmitCount(kEmitClassStreams);
        if (!early_filled && !(emit_delta & kDeltaStreams))
          EmitCount(kEmitClassConst);
      }
    }
  }
#endif
  if (!pipeline || (!emit_bind && !BindTargets(targets)))
    return false;
  // wwe2k14 (2026-11-15, wwe2k14_run_emit): BindTargets' framebuffer memo's epochs, as it left them (the next draw's
  // bind hold compares them).
  [[maybe_unused]] const uint64_t emit_surface_epoch = SurfaceEpochLocked();
  [[maybe_unused]] const uint64_t emit_framebuffer_epoch = FramebufferEpochLocked();
  if (heavy::g.init > 0)  // wwe2k14 (2026-11-13, wwe2k14_heavy_scene_scale): after the caches kept the full size
    HeavyDrawLocked(targets, viewport.viewport, viewport.scissor, vs->hash, ps ? ps->hash : 0);
  plume::RenderCommandList *cmd = s.command_list;
  // (wwe2k14 2026-11-15, wwe2k14_run_emit: SetViewport is called on an emitted draw too: HeavyDrawLocked above may
  // scale the viewport and scissor, and SetViewport's own filter is the cheap test.)
  SetViewport(cmd, viewport.viewport, viewport.scissor, targets.color_count);

  if (!emit_bind) {  // wwe2k14 (2026-11-15, wwe2k14_run_emit): the layout and pipeline binds (not reindented)
  if (!g_bound.layout) {
    cmd->setGraphicsPipelineLayout(s.draw_layout.get());
    cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
    cmd->setGraphicsDescriptorSet(s.texture_set.get(), 1);
    cmd->setGraphicsDescriptorSet(s.texture_set.get(), 2);
    cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 3);
    cmd->setGraphicsDescriptorSet(s.texture_set.get(), 4);
    g_bound.layout = true;
    g_bound.pipeline = nullptr;
    std::fill(std::begin(g_bound.root_set), std::end(g_bound.root_set), false);
    std::fill(std::begin(g_bound.constant_sets), std::end(g_bound.constant_sets), nullptr);
  }
  if (g_bound.pipeline != pipeline) {
    // banjo-nx: NVK's prefetch hint (the Switch); the record worker gives it itself, on the core that binds.
    if (!banjo::renut_gpu::record::IsProxy(cmd))
      banjo::renut_gpu::BeforePipelineBind(pipeline);
    cmd->setPipeline(pipeline);
    g_bound.pipeline = pipeline;
    // Vulkan: a pipeline without the constant as dynamic state overwrites it.
    if (IsVulkan())
      g_bound.blend_constant_set = false;
  }
  }  // wwe2k14 (2026-11-15): end of the layout and pipeline binds (wwe2k14_run_emit)
  float blend_constant[4];
  if (DrawBlendConstant(dev, key, blend_constant) &&
      !(g_bound.blend_constant_set &&
        std::memcmp(blend_constant, g_bound.blend_constant, sizeof(blend_constant)) == 0)) {
    if (SetBlendConstant(cmd, blend_constant)) {
      std::memcpy(g_bound.blend_constant, blend_constant, sizeof(blend_constant));
      g_bound.blend_constant_set = true;
    } else {
      static bool logged = false;
      if (!logged) {
        logged = true;
        RGPU_WARN("Draws blend with the blend constant, which this backend cannot set");
      }
    }
  }
  if (emit_bind) {
    // wwe2k14 (2026-11-15, wwe2k14_run_emit): no push constant due, the three uniform buffers bound at these addresses
    // in this list, no constant set bound, the shared words set (the bind hold): nothing below would record or change.
  } else if (UsesVulkanBindings()) {  // banjo-nx: and deko3d
    // banjo-nx (banjo_renut_push_point_only): with the constants in uniform buffers only point_sprite_gs reads the
    // push constant, so the other draws do not push it (NVK: a root-table upload a draw less).
    if (key.point_sprite || !banjo::renut_gpu::PushPointOnly()) {
      const DrawPushConstants push{vs_alloc.gpu_address, ps_alloc.gpu_address, sc_alloc.gpu_address};
      cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
    }
    // banjo-nx: what the guest shaders read.
    if (pushed) {
#if defined(PLUME_DEKO3D)
      // banjo-nx (2026-10-19, banjo_deko3d_push_constants): the three fixed buffers (bindings 0, 1, 2), and bound
      // textures read from the renderer's copy of the shared constants.
      plume::Deko3DBindUniform(cmd, 0, g_pushed_buffers.address, kFloatConstantsUboBytes);
      plume::Deko3DBindUniform(cmd, 1, g_pushed_buffers.address + kPushedFloatStride, kFloatConstantsUboBytes);
      plume::Deko3DBindUniform(cmd, 2, g_pushed_buffers.address + kPushedSharedOffset, u32(sizeof(SharedConstants)));
      std::fill(std::begin(g_bound.constant_sets), std::end(g_bound.constant_sets), nullptr);  // rebind after
      if (!g_bound.shared_words_set) {
        plume::Deko3DSetSharedWords(cmd, &g_bound.pushed_shared, u32(sizeof(SharedConstants)));
        g_bound.shared_words_set = true;
      }
#endif
    } else {
#if defined(PLUME_DEKO3D)
      if (g_bound.shared_words_set) {
        plume::Deko3DSetSharedWords(cmd, nullptr, 0);
        g_bound.shared_words_set = false;
      }
#endif
      BindConstantSet(cmd, kVertexConstantsSet, vs_alloc.float_constants_set, vs_alloc.ref.offset);
      BindConstantSet(cmd, kPixelConstantsSet, ps_alloc.float_constants_set, ps_alloc.ref.offset);
      BindConstantSet(cmd, kSharedConstantsSet, sc_alloc.shared_constants_set, sc_alloc.ref.offset);
    }
  } else {
    SetRootDescriptor(cmd, vs_alloc.ref, kDrawRootVertexConstants);
    SetRootDescriptor(cmd, ps_alloc.ref, kDrawRootPixelConstants);
    SetRootDescriptor(cmd, sc_alloc.ref, kDrawRootSharedConstants);
    SetRootDescriptor(cmd, fetch_alloc.ref, kDrawRootVertexFetchData);
    SetRootDescriptor(cmd, plume::RenderBufferReference(memexport), kDrawRootMemExport);
  }
  if (emit_bind_check) {
    // wwe2k14 (2026-11-15, wwe2k14_run_emit_verify): the full binds ran; the hold claimed they would record nothing,
    // so the tracked state they write is as before them (framebuffer, pipeline, layout, shared words, constant sets,
    // the targets' layouts, the epochs BindTargets' memo keys on). SetViewport runs on both paths: not compared.
    EmitBindSnap after;
    emit_snap(after);
    const char *field = nullptr;
    if (after.framebuffer != emit_before.framebuffer)
      field = "framebuffer";
    else if (after.pipeline != emit_before.pipeline || after.layout != emit_before.layout)
      field = "pipeline or layout";
    else if (after.shared_words_set != emit_before.shared_words_set ||
             std::memcmp(after.constant_sets, emit_before.constant_sets, sizeof(after.constant_sets)) != 0)
      field = "uniform bindings";
    else if (std::memcmp(after.layouts, emit_before.layouts, sizeof(after.layouts)) != 0)
      field = "target layouts";
    else if (after.surface_epoch != emit_before.surface_epoch ||
             after.framebuffer_epoch != emit_before.framebuffer_epoch)
      field = "surface or framebuffer epoch";
    if (field)
      EmitDifference(field, "the full binds changed what the hold claimed bound", chain.seq, vs, ps);
  }

  drawprof::Mark(drawprof::kStreams);
  // wwe2k14 (2026-11-15, wwe2k14_draw_merge; i-draw-merge.md): a constants-only draw whose binds the run emitter held
  // leaves the streams the previous draw bound: BindStreams would bind the same views (each stream's key is made of the
  // fetch words and strides (unchanged chunks), the vertex buffer object's words in guest memory (compared), the same
  // shader, declaration and layout, and the same first vertex and range (Geometry compared); in the same flush interval
  // and frame a cached copy is the one the previous draw proved, an uncached one the previous draw's queued allocation,
  // filled from the same guest bytes at the same flush), on the same list with no vertex buffer bound since. A verify
  // run's draw binds in full and must record no vertex buffer bind.
  bool merge_no_gpu_streams = true;
  for (u32 i = 0; i < kMaxVertexStreams; ++i)
    merge_no_gpu_streams = merge_no_gpu_streams && gpu_streams.bytes[i] == 0;
  bool merge_streams = false, merge_stream_check = false;
  [[maybe_unused]] uint64_t merge_vb_before = 0;
  if (merge_take || merge_check) {
    if (!merge_words_read) {
      MergeReadGuestWords(device, call, g_merge.stream_mask, merge_words);
      merge_words_read = true;
    }
    u32 ref = kMergeCounts;
    if (merge_take ? !emit_bind : !(emit_bind || emit_bind_check))
      ref = kMergeRefNoBind;
    else if (!merge_no_gpu_streams || !g_merge.streams_bound)
      ref = kMergeRefExports;
    else if (call.up_vertices || call.up_indices ||  // UP copies: the same pointer may hold other bytes
             !SameGuestWords(merge_words, g_merge.words) || !SameGeometry(geometry, g_merge.geometry) ||
             g_flush_serial != g_merge.flush || g_stream_cache_frame != g_merge.stream_frame ||
             s.list_generation != g_merge.generation || g_vb_binds != g_merge.vb_binds)
      ref = kMergeRefStreams;
    if (ref != kMergeCounts) {
      MergeCount(ref);
    } else if (merge_take) {
      merge_streams = true;
    } else {
      merge_stream_check = true;
      merge_vb_before = g_vb_binds;
    }
  }
  if (merge_streams) {
    MergeCount(kMergeMerged);
  } else if (!BindStreams(device, call, *vs, shader_strides, declaration->layout,
                          declaration->layout_hash, geometry, gpu_streams)) {
    return false;
  } else if (merge_stream_check && g_vb_binds != merge_vb_before) {
    MergeDifference("streams",
                    fmt::format("{} vertex buffer binds where the merge binds none", g_vb_binds - merge_vb_before),
                    chain.seq, vs, ps);
  }
  if (gpu_profile::Timed()) {
    // banjo-nx (package 28b): the GPU profile's draws a frame, and with banjo_renut_diag_gpu_shaders its label.
    // banjo-nx (2026-10-19, render-thread proposal 7): only in the frames the profile times.
    const uint32_t label = banjo::renut_gpu::DiagGpuShadersOn() ? ShaderProfileLabel(targets, ps, key)
                                                                : TargetsProfileLabel(targets);
    if (banjo::renut_gpu::DiagGpuShadersOn())
      gpu_profile::Mark(s, label);
    gpu_profile::CountDraw(s, label);
  }
  // sa2-nx (2026-10-20, sa2_renut_lean_diagnostics): the draw log's check once, not a call per draw.
  if (reuse_keys.draw_log)  // wwe2k14 (2026-11-15): latched (ReuseKeys)
    DrawLog(call, geometry, vs, ps, targets, key, sc, export_count);
  if (g_capture.active) [[unlikely]]  // wwe2k14 (2026-11-20, wwe2k14_frame_capture)
    FrameCaptureDraw(device, device_state, call, geometry, vs, ps, declaration, shader_strides, targets, key, sc,
                     vs_constants, ps_constants, vs_used, ps_used, pushed, replay);
  // banjo-nx (2026-10-19, banjo_renut_resolve_skip): the targets this draw can write.
  for (u32 i = 0; i < targets.color_count && i < key.color_count; ++i)
    if ((key.color_mask >> (4 * i)) & 0xF)
      ++targets.colors[i]->writes;
  if (targets.depth) {
    const u32 dc = key.depth_control;
    const bool depth_writes = (dc & 2) && (dc & 4);
    const bool stencil_writes = (dc & 1) && ((key.stencil_ref_mask >> 16) & 0xFF) != 0;
    if (depth_writes || stencil_writes)
      ++targets.depth->writes;
    if (dc & 1)
      targets.depth->stencil_used = true;  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover)
  }
  Video::NoteDrawLocked();  // banjo-nx (2026-10-19, banjo_deko3d_kick_submit): the open list's draws
  if (geometry.indexed) {
    SetIndexBuffer(cmd, geometry.index_view);
    // banjo-nx: instanced for a tessellation grid (banjo_gpu_tess_grid); 1 for every other indexed draw.
    cmd->drawIndexedInstanced(geometry.index_count, geometry.instance_count, 0, 0, 0);
  } else {
    cmd->drawInstanced(geometry.vertex_count, geometry.instance_count, 0, 0);
  }
  if (export_count) {
    FinishMemExportLocked(s, exports, export_count, export_offsets);
    g_bound.framebuffer = nullptr;  // the copies end any render pass
  }
#if defined(PLUME_DEKO3D)
  // wwe2k14 (2026-11-15, wwe2k14_run_early): the front half this completed draw derived, for the next chain draw's
  // early test (only here: a draw that returns earlier leaves g_early.seq at an older draw, which no later draw follows).
  // An early draw's are the stored ones already (its seq alone moves on).
  if (erk.run_early) {
    if (!early_storable || !chain.seq || gathered_exports != 0) {
      g_early.seq = 0;
    } else if (early) {
      g_early.seq = chain.seq;
    } else {
      g_early.seq = chain.seq;
      g_early.vs = vs;
      g_early.ps_found = ps_found;
      g_early.vs_entry = vs->entry;
      g_early.ps_entry = ps_found ? ps_found->entry : nullptr;
      g_early.declaration = declaration;
      g_early.shader_strides = shader_strides;
      g_early.layout_hash = declaration->layout_hash;
      g_early.primitive = call.primitive;
      g_early.texture_mask = texture_mask;
      g_early.ps_drawn = ps;
      g_early.depth_dropped = depth_dropped;
      g_early.targets = targets;
    }
  }
  // wwe2k14 (2026-11-15, wwe2k14_run_emit): what this completed draw left bound, for the next early draw's bind hold
  // (read at the end, so whatever this draw did after its binds is in it).
  if (emit_now && chain.seq) {
    g_emit.seq = chain.seq;
    g_emit.generation = s.list_generation;
    g_emit.sync = g_sync_serial;
    g_emit.surface_epoch = emit_surface_epoch;
    g_emit.framebuffer_epoch = emit_framebuffer_epoch;
    g_emit.framebuffer = g_bound.framebuffer;
    g_emit.pipeline = g_bound.pipeline;
    g_emit.pushed_address = g_pushed_buffers.address;
  }
  // wwe2k14 (2026-11-15, wwe2k14_draw_merge): what this completed chain draw used, for the next draw's merge tests (at
  // the end, so whatever this draw did after its geometry and streams is in it: SyncBound's count, binds, flushes).
  if (mrk.draw_merge && chain.seq) {
    u32 merge_mask = 0;
    for (u32 i = 0; i < kMaxVertexStreams; ++i)
      if (declaration->layout.streams[i].used)
        merge_mask |= 1u << i;
    g_merge.seq = chain.seq;
    g_merge.sync = g_sync_serial;
    g_merge.generation = s.list_generation;
    g_merge.flush = g_flush_serial;
    g_merge.stream_frame = g_stream_cache_frame;
    g_merge.vb_binds = g_vb_binds;
    g_merge.call = call;
    g_merge.vs = vs;
    g_merge.ps = ps_found;
    g_merge.declaration = declaration;
    g_merge.geometry = geometry;
    g_merge.geometry_reusable = geometry.reusable && !call.tessellation && !call.up_indices && !call.up_vertices;
    g_merge.streams_bound = merge_no_gpu_streams;
    // The guest words as this draw's steps read them: a merged draw's are the ones it compared (same call and
    // declaration, so the same stream mask); otherwise read now.
    if (!(merge_words_read && merge_mask == g_merge.stream_mask))
      MergeReadGuestWords(device, call, merge_mask, merge_words);
    g_merge.words = merge_words;
    g_merge.stream_mask = merge_mask;
  }
#endif
  return true;
}

namespace detail {

void ReleaseCacheCopiesLocked(uint32_t slot) {
  g_copy_pool.ReleaseSlot(slot);
}

void CompleteMemExportsLocked(uint32_t slot) {
  SlotExports &exports = g_exports[slot];
  if (exports.pending.empty())
    return;
  auto &s = State();
  plume::RenderBuffer *readback = s.memexport_readback[slot].get();
  if (const auto *data = readback ? static_cast<const u8 *>(readback->map()) : nullptr) {
    for (const PendingExport &p : exports.pending) {
      if (u8 *guest = GuestPhysicalPtr<u8>(p.base)) {
        std::memcpy(guest, data + p.offset, p.size);
        // banjo-nx: the store cards (sa2-nx: SA2's generated code marks them too since 2026-10-20).
        rex::memory::MarkStoreCardsAt(StoreCards(), 0xA0000000u + (p.base & 0x1FFFFFFFu), p.size);
      }
    }
    readback->unmap();
  }
  exports.pending.clear();
  exports.used = 0;
  RebuildExportGranules();
  // banjo-nx (2026-10-17): guest memory changed under the draws: cached copies are proven again
  // (banjo_renut_exact_streams), as after a kick.
  ++g_flush_serial;
}

} // namespace detail

void ForgetVertexDeclarationLocked(u32 declaration_va) {
  if (declaration_va == g_last_declaration_va) {
    g_last_declaration_va = 0;
    g_last_declaration = nullptr;
  }
}

void AdvanceStreamCacheFrameLocked() {
  HeavyFrameLocked();  // wwe2k14 (2026-11-13, wwe2k14_heavy_scene_scale)
  banjo::renut_gpu::ResolveTraceFrameStart();
  // banjo-nx (2026-10-19): banjo_renut_store_cards_verify's diagnostics, every 10 s.
  if (banjo::renut_gpu::StoreCardsVerifyOn()) {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::seconds(10)) {
      last = now;
      uint64_t host[3] = {};
#if !defined(__SWITCH__)
      for (int i = 0; i < 3; ++i)
        host[i] = RexStoreCardsHostBytes(i);
#endif
      // Written cards in each view's part of the table (0: written): A, C, E (512 MB each) and 7F (16 MB).
      uint32_t zero[4] = {};
      if (const u8 *cards = StoreCards()) {
        for (u32 i = 0; i < 0x20000u; ++i) {
          zero[0] += cards[0xA0000u + i] == 0;
          zero[1] += cards[0xC0000u + i] == 0;
          zero[2] += cards[0xE0000u + i] == 0;
        }
        for (u32 i = 0; i < 0x1000u; ++i)
          zero[3] += cards[0x7F000u + i] == 0;
      }
      std::string samples = fmt::format(" (written cards now: A {} C {} E {} 7F {} of 131072/131072/131072/4096)",
                                        zero[0], zero[1], zero[2], zero[3]);
      for (uint32_t i = 0; i < g_card_sample_count; ++i)
        samples += fmt::format(" {:05X}{}{}{}{}", g_card_samples[i] & 0xFFFFFFF, (g_card_samples[i] >> 28) & 1 ? "a" : "",
                               (g_card_samples[i] >> 29) & 1 ? "c" : "", (g_card_samples[i] >> 30) & 1 ? "e" : "",
                               (g_card_samples[i] >> 31) & 1 ? "f" : "");
      RGPU_INFO("[cards] 10 s: {} pages read, {} found written (view A {}, C {}, E {}, 7F {}); {} copies written only "
                "through the page before; {} hashed after a written page with their bytes unchanged; host writers "
                "marked {:.1f} MB of the physical views and {:.1f} MB elsewhere in {} calls; {} checks of memory outside the "
                "physical views; first pages:{}",
                g_card_diag[0], g_card_diag[1], g_card_diag[2], g_card_diag[3], g_card_diag[4], g_card_diag[5],
                g_card_diag[6], g_card_diag[7], double(host[0]) / double(1u << 20), double(host[1]) / double(1u << 20),
                host[2], g_card_diag[8], samples);
      std::fill(std::begin(g_card_diag), std::end(g_card_diag), 0);
      g_card_sample_count = 0;
    }
  }
  g_trace_draws = 0;
  // Copies whose guest bytes changed (ContentVerifier), unless made again
  // since they were checked.
  static std::vector<decltype(g_stream_verifier)::Check> stale;
  g_stream_verifier.Flush();
  g_stream_verifier.TakeStale(stale);
  for (const auto &check : stale) {
    auto it = g_stream_cache.find(check.key);
    if (it == g_stream_cache.end())
      continue;
    CachedStream &c = it->second;
    if (!c.copy || c.hash != check.hash)
      continue;
    DropCachedCopy(c);
    c.stable = 0;
    c.checked_frame = UINT64_MAX;
    c.dynamic = ++c.drops >= kMaxCacheDrops;
    banjo::renut_gpu::CountLateStale(1);  // banjo-nx: drawn from its old copy until now
  }
  stale.clear();

  static std::vector<decltype(g_index_verifier)::Check> stale_indices;
  g_index_verifier.Flush();
  g_index_verifier.TakeStale(stale_indices);
  for (const auto &check : stale_indices) {
    auto it = g_index_cache.find(check.key);
    if (it == g_index_cache.end())
      continue;
    CachedIndices &c = it->second;
    if (!c.copy || c.hash != check.hash)
      continue;
    DropCachedIndices(c);
    c.stable = 0;
    c.checked_frame = UINT64_MAX;  // hashed again by TrackIndices
    c.dynamic = ++c.drops >= kMaxCacheDrops;
    banjo::renut_gpu::CountLateStale(1);  // banjo-nx: drawn from its old copy until now
  }
  stale_indices.clear();

  if (++g_stream_cache_frame % 60)
    return;
  // The memos may hold entries about to go.
  g_stream_memo.Clear();
  g_index_memo.Clear();
  // banjo-nx: banjo_renut_memory_policy's idle time (Renut's kStreamCacheIdleFrames without it).
  const uint64_t idle_frames = banjo::renut_gpu::StreamCacheIdleFrames(kStreamCacheIdleFrames);
  std::erase_if(g_stream_cache, [idle_frames](auto &entry) {
    if (g_stream_cache_frame - entry.second.last_used < idle_frames)
      return false;
    DropCachedCopy(entry.second);
    ::wwe2k14::stageprof::SpikeCount(::wwe2k14::stageprof::kSpStreamEvict);  // wwe2k14 (2026-11-14): wwe2k14_spike_ms
    banjo::renut_gpu::CountStreamConversion(banjo::renut_gpu::kConvEvicted, 0);  // wwe2k14 (i-stream-cache)
    return true;
  });
  std::erase_if(g_index_cache, [idle_frames](auto &entry) {
    if (g_stream_cache_frame - entry.second.last_used < idle_frames)
      return false;
    DropCachedIndices(entry.second);
    ::wwe2k14::stageprof::SpikeCount(::wwe2k14::stageprof::kSpStreamEvict);  // wwe2k14 (2026-11-14): wwe2k14_spike_ms
    return true;
  });
}

StreamCacheMemory StreamCacheMemoryLocked() {
  StreamCacheMemory usage;
  usage.pool_bytes = g_copy_pool.Bytes();
  usage.cached_bytes = g_stream_cache_bytes;
  usage.streams = g_stream_cache.size();
  usage.index_ranges = g_index_cache.size();
  return usage;
}

namespace {

// Clears on explicit targets (framebuffer bound as for a draw). A color clear
// reaches the targets over the same EDRAM in other host formats too
// (ColorAliasesLocked): on the console the clear writes the memory, whatever
// format a surface reads it as. N&B's paint shop clears its glow buffer
// through the 8-bit view of that EDRAM, then adds the glow particles through a
// 16-bit float view; the float target kept the frames before, and the glow
// piled up into drips.
void ClearTargets(const Targets &all, u32 flags, const plume::RenderRect &rect, const float color[4],
                  float depth, u32 stencil) {
  // wwe2k14 (2026-11-11, wwe2k14_clear_depth_only): no colour is cleared: the depth target alone (binding the colour
  // targets would copy their handed-over resolves).
  Targets only;
  const bool depth_only = !(flags & 0xF) && all.depth && all.color_count && ClearDepthOnlyOn();
  if (depth_only) {
    only = all;
    for (uint32_t i = 0; i < only.color_count; ++i)
      only.colors[i] = nullptr;
    only.color_count = 0;
    ++g_copy_fix_counts[1];
  }
  const Targets &t = depth_only ? only : all;
  if (banjo::renut_gpu::ResolveTraceOn()) {
    RGPU_INFO("[trace] clear {:X} rect ({},{})-({},{}) of {}x{}, colour {} {} {} {}, depth {}, stencil {}", flags,
              rect.left, rect.top, rect.right, rect.bottom, t.width, t.height, color[0], color[1], color[2], color[3],
              depth, stencil);  // sa2-nx (2026-10-28): the values too
  }
  if (rect.right <= rect.left || rect.bottom <= rect.top)
    return;
  if (!g_strip_clears.empty()) {  // wwe2k14_strip_handover: a whole colour clear replaces the held clears
    for (uint32_t i = 0; i < t.color_count; ++i) {
      if (t.colors[i] && (flags & (1u << i)) && rect.left <= 0 && rect.top <= 0 &&
          rect.right >= int32_t(t.colors[i]->width) && rect.bottom >= int32_t(t.colors[i]->height))
        DropStripClearsLocked(t.colors[i]);
    }
  }
  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover): before the target is bound for the clear.
  if (t.depth && t.depth->handed)
    DepthHandOverBeforeBindLocked(t.depth, &rect, flags);
  // sa2-nx (2026-10-28, sa2_renut_colour_handover): a clear of a target's whole colour: its destinations take the image.
  for (uint32_t i = 0; i < t.color_count; ++i) {
    if (t.colors[i] && t.colors[i]->handed && (flags & (1u << i)) && rect.left <= 0 && rect.top <= 0 &&
        rect.right >= int32_t(t.colors[i]->width) && rect.bottom >= int32_t(t.colors[i]->height))
      ColourHandOverBeforeBindLocked(t.colors[i], true);
  }
  if (t.depth && (flags & 0x20)) {
    t.depth->stencil_used = true;
    t.depth->stencil_stale = false;  // wwe2k14_depth_clear_take
  }
  if (!BindTargets(t))
    return;
  plume::RenderCommandList *cmd = State().command_list;
  plume::RenderRect host_rect = ScaleRect(rect, t.scale);
  // wwe2k14 (2026-11-13, wwe2k14_heavy_scene_scale): a part clear of the scaled scene is of the scaled part (a strip's
  // clear-after would wipe the next strip's source otherwise); a whole clear stays whole (it covers the part).
  if (heavy::g.init > 0) {
    const bool scaled = HeavyScaledLocked(t);
    const bool whole = rect.left <= 0 && rect.top <= 0 && rect.right >= int32_t(t.width) &&
                       rect.bottom >= int32_t(t.height);
    if (scaled && !whole)
      host_rect = HeavyRectLocked(host_rect);
    // 2026-11-14: 'whole' passed (it was left at false: a whole clear in the phase was recorded as the scaled part).
    HeavyWroteLocked(t, scaled, flags & 0xF, (flags & 0x30) != 0, whole);
  }
  const plume::RenderColor clear_color(color[0], color[1], color[2], color[3]);
  // banjo-nx (2026-10-19, render-thread proposal 20): scratch vectors kept between clears (render thread only).
  static std::vector<HostSurface *> aliases;
  static std::vector<HostSurface *> found;
  aliases.clear();
  // sa2-nx (2026-10-28, sa2_renut_clear_repeat): a whole clear of a target that holds exactly that clear already (its
  // last whole clear had the same values, and neither a write nor a new image since: writes and generation as that
  // clear left them) is not sent; everything else about it is as before. SA2 clears its scene target whole twice at
  // the start of a frame. Draws and clears are what count a target's writes; a hand-over or a rebuild changes its
  // generation.
  const bool repeat_on = ClearRepeatOn();
  const auto whole = [&](const HostSurface *s) {
    return rect.left <= 0 && rect.top <= 0 && rect.right >= int32_t(s->width) && rect.bottom >= int32_t(s->height);
  };
  for (uint32_t i = 0; i < t.color_count; ++i) {
    if (!(flags & (1u << i)))
      continue;
    HostSurface *c = t.colors[i];
    const bool repeat = repeat_on && whole(c) && c->clear_known && c->clear_generation == c->generation &&
                        c->clear_writes == c->writes && std::memcmp(c->clear_color, color, sizeof(c->clear_color)) == 0;
    ++c->writes;  // banjo-nx (banjo_renut_resolve_skip)
    if (repeat)
      CountRepeatedClear();
    else
      cmd->clearColor(i, clear_color, &host_rect, 1);
    c->clear_known = whole(c);
    c->clear_generation = c->generation;
    c->clear_writes = c->writes;
    std::memcpy(c->clear_color, color, sizeof(c->clear_color));
    ColorAliasesLocked(t.colors[i], found);
    for (HostSurface *alias : found) {
      if (std::find(aliases.begin(), aliases.end(), alias) == aliases.end() &&
          std::find(t.colors, t.colors + t.color_count, alias) == t.colors + t.color_count)
        aliases.push_back(alias);
    }
  }
  if (t.depth && (flags & 0x30)) {
    HostSurface *d = t.depth;
    const bool zc = (flags & 0x10) != 0, sc = (flags & 0x20) != 0;
    const bool same = whole(d) && d->clear_generation == d->generation && d->clear_writes == d->writes;
    const bool repeat = repeat_on && same &&
                        (!zc || (d->clear_depth_known && std::memcmp(&d->clear_depth, &depth, sizeof(depth)) == 0)) &&
                        (!sc || (d->clear_stencil_known && d->clear_stencil == (stencil & 0xFF)));
    ++d->writes;  // banjo-nx (banjo_renut_resolve_skip)
    if (repeat)
      CountRepeatedClear();
    else
      cmd->clearDepthStencil(zc, sc, depth, stencil & 0xFF, &host_rect, 1);
    // sa2-nx (sa2_renut_clear_repeat): what the target holds now; a part it did not clear keeps what was known of it
    // only while the image and its writes are the ones that knowledge was of.
    if (!whole(d)) {
      d->clear_depth_known = d->clear_stencil_known = false;
    } else {
      if (!same)
        d->clear_depth_known = d->clear_stencil_known = false;
      if (zc) {
        d->clear_depth_known = true;
        d->clear_depth = depth;
      }
      if (sc) {
        d->clear_stencil_known = true;
        d->clear_stencil = stencil & 0xFF;
      }
    }
    d->clear_generation = d->generation;
    d->clear_writes = d->writes;
  }
  for (HostSurface *alias : aliases) {
    Targets a;
    a.colors[a.color_count++] = alias;
    a.width = alias->width;
    a.height = alias->height;
    a.scale = alias->scale;
    const plume::RenderRect alias_rect(
        std::min(rect.left, int32_t(alias->width)), std::min(rect.top, int32_t(alias->height)),
        std::min(rect.right, int32_t(alias->width)), std::min(rect.bottom, int32_t(alias->height)));
    if (alias_rect.right <= alias_rect.left || alias_rect.bottom <= alias_rect.top || !BindTargets(a))
      continue;
    const plume::RenderRect alias_host = ScaleRect(alias_rect, a.scale);
    ++alias->writes;  // banjo-nx (banjo_renut_resolve_skip)
    alias->clear_known = false;  // sa2-nx (sa2_renut_clear_repeat): not followed through aliases
    cmd->clearColor(0, clear_color, &alias_host, 1);
  }
}

// Depth resolve (shaders/host/depth_resolve.hlsli): 'src' of the depth target
// to ('dest_x', 'dest_y') of the destination and of its guest words, in guest
// pixels (the destination is of the surface's scale).
bool ResolveDepth(HostSurface *surface, HostTexture *dest, const ClearRect &src, i32 dest_x,
                  i32 dest_y, bool words = true) {
  const RenderScale scale = surface->scale;
  auto &s = State();
  const uint32_t variant = surface->samples != plume::RenderSampleCount::COUNT_1 ? 1 : 0;
  const uint32_t source_slot = SurfaceSampleSlotLocked(surface);
  if (!s.depth_resolve_float_pipeline[variant])
    words = true;  // banjo-nx (banjo_renut_depth_words_lazy): no depth-only pipeline
  if (source_slot == kInvalidDescriptor || !dest->depth_framebuffer ||
      !s.depth_resolve_pipeline[variant]) {
    if (heavy::g_stretch.on && heavy::g_stretch.source == surface)
      HeavyFailedLocked("a depth resolve of the scaled scene could not be drawn");
    return false;
  }
  plume::RenderCommandList *cmd = s.command_list;
  static const uint32_t kProfileLabel = gpu_profile::Label("depth resolves");
  gpu_profile::Mark(s, kProfileLabel);
  ResolveSplitMark(words ? "depth drawn with words" : "depth drawn", surface, dest, uint32_t(src.x2 - src.x1),
                   uint32_t(src.y2 - src.y1));
  TransitionSurfaceLocked(surface, plume::RenderTextureLayout::SHADER_READ);
  TransitionTextureLocked(dest, plume::RenderTextureLayout::COLOR_WRITE);
  TransitionTextureLocked(dest->words.get(), plume::RenderTextureLayout::COLOR_WRITE);
  cmd->setFramebuffer(dest->depth_framebuffer.get());
  // Pixel coordinates are destination texels.
  cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(dest->alloc_width),
                                          float(dest->alloc_height)));
  cmd->setScissors(ScaleRect(plume::RenderRect(dest_x, dest_y, dest_x + (src.x2 - src.x1),
                                               dest_y + (src.y2 - src.y1)),
                             surface->scale));
  cmd->setGraphicsPipelineLayout(s.utility_layout.get());
  cmd->setPipeline(words ? s.depth_resolve_pipeline[variant].get() : s.depth_resolve_float_pipeline[variant].get());
  cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
  cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 1);
  cmd->setGraphicsDescriptorSet(s.texture_set.get(), 2);  // banjo-nx: the stencil view, read as uint
  UtilityPush push{};
  push.scale[0] = push.scale[1] = 1.0f;
  push.translate[0] = float(scale.Coord(src.x1) - scale.Coord(dest_x));
  push.translate[1] = float(scale.Coord(src.y1) - scale.Coord(dest_y));
  if (heavy::g_stretch.on && heavy::g_stretch.source == surface) {
    // wwe2k14 (2026-11-13, wwe2k14_heavy_scene_scale): the destination pixel's place in the scaled part (the scene's
    // targets are 1x: HeavyFrameLocked), read nearest (depth_resolve.hlsli).
    push.scale[0] = heavy::g_stretch.fx;
    push.scale[1] = heavy::g_stretch.fy;
    push.translate[0] = float(src.x1 - dest_x) * heavy::g_stretch.fx;
    push.translate[1] = float(src.y1 - dest_y) * heavy::g_stretch.fy;
    ++heavy::g.stretched[1];
  }
  push.texture_index = source_slot;
  push.sampler_index = kPointClampSamplerSlot;
  // banjo-nx (2026-10-18, banjo_renut_depth_words_stencil): the stencil in the words' low byte (depth_resolve.hlsli),
  // which N&B's depth of field reads to keep the characters sharp. The resolve reads no sampler: the index is the
  // stencil view's slot.
  if (banjo::renut_gpu::DepthWordsStencilOn() && words) {
    if (const uint32_t stencil_slot = SurfaceStencilSlotLocked(surface); stencil_slot != kInvalidDescriptor) {
      push.sampler_index = stencil_slot;
      push.param1 = 1.0f;
    }
  }
  // D3DFMT_D24FS8 (GPU texture format 24_8_FLOAT) stores 20e4 float depth.
  push.param0 = GpuTextureFormat(surface->format_word & 0x3F) == GpuTextureFormat::Fmt24_8_Float
                    ? 1.0f
                    : 0.0f;
  cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  cmd->drawInstanced(3, 1, 0, 0);
  TransitionTextureLocked(dest, plume::RenderTextureLayout::SHADER_READ);

  // The draw path binds its own layout, pipeline, targets and viewport again.
  g_bound.framebuffer = nullptr;
  g_bound.pipeline = nullptr;
  g_bound.layout = false;
  g_bound.viewport_set = false;
  return true;
}

// ---------------------------------------------------------------------------
// Depth hand-over (banjo-nx, 2026-10-19, banjo_deko3d_depth_handover)
// ---------------------------------------------------------------------------
// A depth resolve of a whole single-sampled depth target into a destination of its size, without the words
// (banjo_renut_depth_words_lazy), is not drawn: the destination's content stays in the target's image (handed_from,
// with the generation and writes it had), and a bind of the destination samples that image through a depth view with
// the destination's component mapping. The float the resolve writes is the depth it loads (depth_resolve.hlsli), so the
// shaders read the same values. Before the target is bound again (a draw or a clear: BindTargets), or goes, the
// resolve is drawn after all (MaterialiseLocked), from the image still unchanged; so is it for a draw that has the
// target as its own depth target. A clear of the target's whole depth (and its stencil, or of a target whose stencil
// nothing uses) instead gives the image to the destination (held) and the destination's previous one, or a new one,
// to the target, which the clear then fills. The shadow maps are resolved once a frame, sampled by the scene and
// cleared whole at the start of the next frame's shadow pass: they are never copied.

std::vector<HostTexture *> g_handed;  // destinations whose content is a target's current image

void UnhandLocked(HostTexture &d) {
  if (!d.handed_from)
    return;
  if (d.handed_from->handed)
    --d.handed_from->handed;
  d.handed_from = nullptr;
  std::erase(g_handed, &d);
}

// Draws the resolve left out into the destination's own targets, from where its content is.
bool MaterialiseLocked(HostTexture &d, bool words) {
  ++g_texture_epoch;
  const ClearRect src{d.last_src[0], d.last_src[1], d.last_src[2], d.last_src[3]};
  if (HostSurface *source = d.handed_from) {
    const bool same = source->texture && source->generation == d.handed_generation &&
                      source->writes == d.handed_writes;
    UnhandLocked(d);
    g_split_why = "materialise";  // wwe2k14_gpu_resolve_split
    const bool made = same && ResolveDepth(source, &d, src, d.last_dest_x, d.last_dest_y, words);
    g_split_why = "resolve";
    if (made) {
      d.words_current = words;
      banjo::renut_gpu::CountHandOver(3);
      return true;
    }
    banjo::renut_gpu::CountHandOver(5);
    return false;
  }
  if (!d.held || !d.held_current)
    return false;
  d.held_current = false;
  // The taken image as the target it was taken from, for ResolveDepth.
  HostSurface image;
  image.width = d.width;
  image.height = d.height;
  image.scale = d.scale;
  image.depth = true;
  image.format = d.held->format;
  image.samples = d.held->samples;
  image.format_word = d.held->format_word;
  SwapDepthImageLocked(image, *d.held);
  const bool ok = ResolveDepth(&image, &d, src, d.last_dest_x, d.last_dest_y, words);
  SwapDepthImageLocked(image, *d.held);
  if (ok) {
    d.words_current = words;
    banjo::renut_gpu::CountHandOver(3);
    banjo::renut_gpu::CountHandOver(4);
  } else {
    banjo::renut_gpu::CountHandOver(5);
  }
  return ok;
}

// A resolve into 'd' left in the target's image when it can be (true). Otherwise (false, the resolve is drawn) a
// destination still holding other content gets it first when the resolve does not cover it.
bool HandOverResolveLocked(HostSurface *s, HostTexture *d, const ClearRect &src, i32 dest_x, i32 dest_y,
                           bool words) {
  const bool whole = src.x1 == 0 && src.y1 == 0 && src.x2 == int32_t(s->width) && src.y2 == int32_t(s->height) &&
                     dest_x == 0 && dest_y == 0;
  // wwe2k14 (2026-11-13, wwe2k14_heavy_scene_scale): not for the scaled scene (drawn stretched instead).
  const bool can = !heavy::g_no_handover && IsDeko3D() && banjo::renut_gpu::DepthHandOverOn() && !words && whole &&
                   s->texture &&
                   s->samples == plume::RenderSampleCount::COUNT_1 && d->width == s->width &&
                   d->height == s->height && d->scale == s->scale && d->alloc_width == s->scale.Size(s->width) &&
                   d->alloc_height == s->scale.Size(s->height) && d->dimension == TextureDimension::Tex2D &&
                   !d->stacked && d->extra_levels == 0 && d->mip_levels == 1;
  if (!can) {
    if (d->handed_from || d->held_current) {
      const bool covers = dest_x == 0 && dest_y == 0 && src.x2 - src.x1 >= int32_t(d->width) &&
                          src.y2 - src.y1 >= int32_t(d->height);
      if (covers) {
        UnhandLocked(*d);
        d->held_current = false;
      } else {
        MaterialiseLocked(*d, false);
      }
    }
    return false;
  }
  UnhandLocked(*d);  // what it held is overwritten
  d->held_current = false;
  d->handed_from = s;
  d->handed_generation = s->generation;
  d->handed_writes = s->writes;
  ++s->handed;
  g_handed.push_back(d);
  ++g_texture_epoch;
  banjo::renut_gpu::CountHandOver(0);
  return true;
}

// The destination takes the target's image; the target takes the destination's previous one (or a new one).
bool TakeImageLocked(HostTexture &d, HostSurface &s) {
  if (d.held && (d.held->host_width != s.scale.Size(s.width) || d.held->host_height != s.scale.Size(s.height) ||
                 d.held->format != s.format || d.held->samples != s.samples)) {
    RetireDepthImageLocked(*d.held);
    d.held.reset();
  }
  if (!d.held) {
    auto image = std::make_shared<DepthImage>();
    if (!MakeDepthImageLocked(s, *image))
      return false;
    d.held = std::move(image);
  }
  UnhandLocked(d);
  SwapDepthImageLocked(s, *d.held);
  d.held_current = true;
  ++g_texture_epoch;
  banjo::renut_gpu::CountHandOver(2);
  return true;
}

void DepthHandOverBeforeBindLocked(HostSurface *surface, const plume::RenderRect *clear_rect, u32 clear_flags) {
  if (!surface || !surface->handed)
    return;
  bool take = clear_rect && (clear_flags & 0x10) &&
              ((clear_flags & 0x20) || !surface->stencil_used || DepthClearTakeOn()) &&
              clear_rect->left <= 0 && clear_rect->top <= 0 && clear_rect->right >= int32_t(surface->width) &&
              clear_rect->bottom >= int32_t(surface->height);
  std::vector<HostTexture *> holders;
  for (HostTexture *d : g_handed)
    if (d->handed_from == surface)
      holders.push_back(d);
  // The last resolve's destination takes the image; any other is drawn.
  for (size_t i = holders.size(); i-- > 0;) {
    HostTexture &d = *holders[i];
    if (take && surface->generation == d.handed_generation && surface->writes == d.handed_writes &&
        TakeImageLocked(d, *surface)) {
      take = false;
      if (!(clear_flags & 0x20) && surface->stencil_used) {
        ++g_copy_fix_counts[2];  // wwe2k14_depth_clear_take
        surface->stencil_stale = true;
      }
      continue;
    }
    MaterialiseLocked(d, false);
  }
}

// banjo-nx (2026-10-18, banjo_deko3d_draw_resolves): a single-sampled colour resolve drawn into the destination
// (shaders/host/resolve_copy_ps.hlsl) rather than copied. deko3d copies images on the copy engine, which plume_deko3d
// fences with a full barrier before and after (the 3D engine idle for the whole copy); a draw is ordered by the usual
// fragment barriers and overlaps the work around it. Same format both sides, 2D level 0, slice 0: every texel is written
// back bit for bit. 'rect' is the source rect and (host_x, host_y) its place in the destination, in host pixels.
bool DrawResolveCopy(HostSurface *surface, HostTexture *dest, const plume::RenderRect &rect, uint32_t host_x,
                     uint32_t host_y) {
  auto &s = State();
  if (!s.resolve_copy_ps || !dest->texture || !dest->render_target || dest->host_format != surface->format ||
      dest->dimension != TextureDimension::Tex2D || dest->stacked)
    return false;
  switch (surface->format) {  // formats a texel load gives back exactly when written as a colour
  case plume::RenderFormat::R8G8B8A8_UNORM:
  case plume::RenderFormat::B8G8R8A8_UNORM:
  case plume::RenderFormat::R16G16B16A16_UNORM:
  case plume::RenderFormat::R16G16B16A16_FLOAT:
  case plume::RenderFormat::R16G16_UNORM:
  case plume::RenderFormat::R8G8_UNORM:
  case plume::RenderFormat::R8_UNORM:
  case plume::RenderFormat::R16_UNORM:
  case plume::RenderFormat::R16_FLOAT:
  case plume::RenderFormat::R16G16_FLOAT:
  case plume::RenderFormat::R32_FLOAT:
  case plume::RenderFormat::R32G32_FLOAT:
  case plume::RenderFormat::R32G32B32A32_FLOAT:
    break;
  default:
    return false;
  }
  const uint32_t source_slot = SurfaceSampleSlotLocked(surface);
  if (source_slot == kInvalidDescriptor)
    return false;
  auto &pipeline = s.resolve_copy_pipelines[uint32_t(surface->format)];
  if (!pipeline) {
    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = s.utility_layout.get();
    desc.vertexShader = s.present_vs.get();
    desc.pixelShader = s.resolve_copy_ps.get();
    desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = plume::RenderCullMode::NONE;
    desc.renderTargetCount = 1;
    desc.renderTargetFormat[0] = surface->format;
    desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
    desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
    pipeline = s.device->createGraphicsPipeline(desc);
    if (!pipeline)
      return false;
    pipeline->setName("renut resolve copy");
  }
  if (!dest->copy_framebuffer) {
    const plume::RenderTexture *targets[] = {dest->texture.get()};
    dest->copy_framebuffer = s.device->createFramebuffer(plume::RenderFramebufferDesc(targets, 1));
    if (!dest->copy_framebuffer)
      return false;
  }
  plume::RenderCommandList *cmd = s.command_list;
  TransitionSurfaceLocked(surface, plume::RenderTextureLayout::SHADER_READ);
  TransitionTextureLocked(dest, plume::RenderTextureLayout::COLOR_WRITE);
  cmd->setFramebuffer(dest->copy_framebuffer.get());
  cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(dest->alloc_width), float(dest->alloc_height)));
  cmd->setScissors(plume::RenderRect(int32_t(host_x), int32_t(host_y), int32_t(host_x) + (rect.right - rect.left),
                                     int32_t(host_y) + (rect.bottom - rect.top)));
  cmd->setGraphicsPipelineLayout(s.utility_layout.get());
  cmd->setPipeline(pipeline.get());
  cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
  cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 1);
  UtilityPush push{};
  push.scale[0] = push.scale[1] = 1.0f;
  push.translate[0] = float(rect.left - int32_t(host_x));
  push.translate[1] = float(rect.top - int32_t(host_y));
  push.texture_index = source_slot;
  push.sampler_index = kPointClampSamplerSlot;
  if (heavy::g_stretch.on && heavy::g_stretch.source == surface) {
    // wwe2k14 (2026-11-13, wwe2k14_heavy_scene_scale): 'rect' (full-size host pixels: the scene's targets are 1x)
    // read from the scaled part, bilinear, clamped to it (resolve_copy_ps.hlsl).
    push.scale[0] = heavy::g_stretch.fx;
    push.scale[1] = heavy::g_stretch.fy;
    push.translate[0] = float(rect.left - int32_t(host_x)) * heavy::g_stretch.fx;
    push.translate[1] = float(rect.top - int32_t(host_y)) * heavy::g_stretch.fy;
    push.sampler_index = kLinearClampSamplerSlot;
    push.param0 = heavy::g_stretch.max_x;
    push.param1 = heavy::g_stretch.max_y;
    ++heavy::g.stretched[0];
  }
  cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  cmd->drawInstanced(3, 1, 0, 0);
  banjo::renut_gpu::CountDrawnResolve();
  // The draw path binds its own layout, pipeline, targets and viewport again.
  g_bound.framebuffer = nullptr;
  g_bound.pipeline = nullptr;
  g_bound.layout = false;
  g_bound.viewport_set = false;
  return true;
}

plume::RenderRect ClampRect(const ClearRect *rect, uint32_t width, uint32_t height) {
  if (!rect)
    return plume::RenderRect(0, 0, int32_t(width), int32_t(height));
  const int32_t x1 = std::clamp(rect->x1, 0, int32_t(width));
  const int32_t y1 = std::clamp(rect->y1, 0, int32_t(height));
  const int32_t x2 = std::clamp(rect->x2, x1, int32_t(width));
  const int32_t y2 = std::clamp(rect->y2, y1, int32_t(height));
  return plume::RenderRect(x1, y1, x2, y2);
}

} // namespace

void ClearStateLocked(const u8 *device_state, u32 flags, const ClearRect *rect,
                      const float color[4], float depth, u32 stencil) {
  auto &s = State();
  if (!Video::EnsureCommandListLocked())
    return;
  SyncBound(s);
  const GuestDevice device(device_state);
  if (!device.valid())
    return;
  Targets targets;
  if (!GatherTargets(device, targets))
    return;

  // D3D clamps clears to the viewport (CDevice viewport floats at 0x3168).
  ClearRect r = rect ? *rect : ClearRect{0, 0, int32_t(targets.width), int32_t(targets.height)};
  const float vx = device.F32(0x3168), vy = device.F32(0x316C);
  const float vw = device.F32(0x3170), vh = device.F32(0x3174);
  if (vw > 0.0f && vh > 0.0f) {
    int32_t vx2 = int32_t(vx + vw), vy2 = int32_t(vy + vh);
    // A target grown for tiling: D3D bounds the viewport by the tile-sized
    // surface, which covers the whole target across the tiles (as for the
    // scissor in ComputeViewport).
    if (targets.width > targets.guest_width && vx2 >= int32_t(targets.guest_width))
      vx2 = int32_t(targets.width);
    if (targets.height > targets.guest_height && vy2 >= int32_t(targets.guest_height))
      vy2 = int32_t(targets.height);
    r.x1 = std::max(r.x1, int32_t(vx));
    r.y1 = std::max(r.y1, int32_t(vy));
    r.x2 = std::min(r.x2, vx2);
    r.y2 = std::min(r.y2, vy2);
  }
  const plume::RenderRect clear_rect = ClampRect(&r, targets.width, targets.height);
  if (clear_rect.right <= clear_rect.left || clear_rect.bottom <= clear_rect.top)
    return;
  ClearTargets(targets, flags, clear_rect, color, depth, stencil);
}

// banjo-nx (2026-10-19, banjo_renut_depth_words_lazy): a destination's first resolves write the words either way.
constexpr uint32_t kDepthWordsProbe = 300;

void EnsureDepthWordsLocked(HostTexture &dest) {
  if (!banjo::renut_gpu::DepthWordsLazyOn())
    return;
  dest.words_wanted = true;
  if (dest.words_current)
    return;
  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover): left in a target's image: drawn now, with the words.
  if (dest.handed_from || dest.held_current) {
    banjo::renut_gpu::CountLazyWords(MaterialiseLocked(dest, true) ? 1 : 2);
    return;
  }
  HostSurface *surface = SurfaceByGenerationLocked(dest.last_source_generation);
  if (surface && surface->writes == dest.last_source_writes) {
    const ClearRect src{dest.last_src[0], dest.last_src[1], dest.last_src[2], dest.last_src[3]};
    if (ResolveDepth(surface, &dest, src, dest.last_dest_x, dest.last_dest_y, true)) {
      dest.words_current = true;
      banjo::renut_gpu::CountLazyWords(1);
      return;
    }
  }
  // The source has changed since: these words are older ones. From now on this destination writes them each time.
  banjo::renut_gpu::CountLazyWords(2);
}

// banjo-nx (2026-10-19, banjo_deko3d_depth_handover): see "Depth hand-over".
uint32_t DepthHandOverSlotLocked(HostTexture &d, const plume::RenderComponentMapping &mapping, BindEffects *fx) {
  if (HostSurface *source = d.handed_from) {
    if (!source->texture || source->generation != d.handed_generation || source->writes != d.handed_writes) {
      UnhandLocked(d);
      banjo::renut_gpu::CountHandOver(5);
      return UINT32_MAX;
    }
    // Not the image of a target of the draw: its resolve is drawn after all.
    if (g_handover_targets && g_handover_targets->depth == source) {
      MaterialiseLocked(d, false);
      return UINT32_MAX;
    }
    const uint32_t slot =
        DepthImageViewSlotLocked(source->texture.get(), source->format, source->handover_views, mapping);
    if (slot == kInvalidDescriptor) {
      MaterialiseLocked(d, false);
      return UINT32_MAX;
    }
    TransitionSurfaceLocked(source, plume::RenderTextureLayout::SHADER_READ);
    if (fx)
      fx->handover_surface = source;
    banjo::renut_gpu::CountHandOver(1);
    return slot;
  }
  if (!d.held || !d.held_current)
    return UINT32_MAX;
  DepthImage &image = *d.held;
  const uint32_t slot = DepthImageViewSlotLocked(image.texture.get(), image.format, image.views, mapping);
  if (slot == kInvalidDescriptor) {
    MaterialiseLocked(d, false);
    return UINT32_MAX;
  }
  TransitionDepthImageLocked(image, plume::RenderTextureLayout::SHADER_READ);
  if (fx)
    fx->handover_image = &image;
  banjo::renut_gpu::CountHandOver(1);
  return slot;
}

// sa2-nx (2026-10-28, sa2_renut_lazy_resolve_mips): the levels the resolves since the last ones left, from level 0 as
// it is now: the same as at those resolves, since only resolves (each widening the region) wrote level 0 since; an
// upload or words copy into it makes them first. The union of the regions is made: outside the resolves' rectangles
// level 0 is unchanged since the levels there were last made, so those come out as they were. Every draw that samples
// the texture binds it first (BindTextureLocked); the present reads the front buffer's level 0 only (1:1 scan-out).
void FlushResolveMipsLocked(HostTexture &t) {
  if (!t.mips_pending)
    return;
  t.mips_pending = false;
  UpdateResolveMipsLocked(&t, t.mips_rect);
  // The draw path binds its own targets, layout, pipeline and viewport again.
  g_bound.framebuffer = nullptr;
  g_bound.pipeline = nullptr;
  g_bound.layout = false;
  g_bound.viewport_set = false;
}

void DepthHandOverForgetLocked(HostTexture &d) {
  UnhandLocked(d);
  d.held_current = false;
  if (d.held) {
    RetireDepthImageLocked(*d.held);
    d.held.reset();
  }
}

void DepthHandOverBeforeRetireLocked(HostSurface *surface) {
  if (!surface || !surface->handed)
    return;
  const bool list = Video::EnsureCommandListLocked();
  std::vector<HostTexture *> holders;
  for (HostTexture *d : g_handed)
    if (d->handed_from == surface)
      holders.push_back(d);
  for (HostTexture *d : holders) {
    if (list) {
      MaterialiseLocked(*d, false);
    } else {
      UnhandLocked(*d);
      banjo::renut_gpu::CountHandOver(5);
    }
  }
}

// ---------------------------------------------------------------------------
// Colour hand-over (sa2-nx, 2026-10-28, sa2_renut_colour_handover; after banjo-nx's depth hand-over above)
// ---------------------------------------------------------------------------
// A resolve of a whole single-sampled colour target into a 2D destination of its size, format and scale (one level,
// at (0, 0)) is not copied: the destination's content stays in the target's image (colour_from, with the target's
// generation and writes then). The present scans the front buffer out of that image (FrontBufferImageLocked), and a
// draw that samples the destination reads it through a view with the destination's component mapping. Before the
// target is bound for draws (or goes, or is a target of a draw that samples the destination, or the destination has
// host levels a sample may read), the copy is made after all (ColourMaterialiseLocked), from the image still
// unchanged, as the resolve would have made it. A clear of the target's whole colour instead hands the image to every
// destination still holding it (one image object they share: colour_held, colour_current) and gives the target the
// image those destinations held before (when none of them holds content in it any more) or a new one; the clear then
// fills that. SA2 resolves its scene twice at the end of each frame (the front buffer and a copy) and clears the
// target whole at the start of the next, and its 512x512 passes resolve twice each and clear whole before the next:
// the copies become swaps of images, and nothing is copied that nothing reads.

std::vector<HostTexture *> g_colour_handed;  // destinations whose content is a target's current image

void ColourUnhandLocked(HostTexture &d) {
  if (!d.colour_from)
    return;
  if (d.colour_from->handed)
    --d.colour_from->handed;
  d.colour_from = nullptr;
  std::erase(g_colour_handed, &d);
}

// The destination's content is no longer the held image (the image object stays, to be swapped in later).
void ColourDropHeldLocked(HostTexture &d) {
  if (!d.colour_current)
    return;
  d.colour_current = false;
  if (d.colour_held && d.colour_held->current_holders)
    --d.colour_held->current_holders;
}

// Lets go of the held image object (retired with its last holder).
void ColourReleaseHeldLocked(HostTexture &d) {
  ColourDropHeldLocked(d);
  if (d.colour_held && d.colour_held.use_count() == 1)
    RetireColourImageLocked(*d.colour_held);
  d.colour_held.reset();
}

// wwe2k14 (2026-11-06): a multisampled colour resolve drawn into the destination (shaders/host/resolve_ms_ps.hlsl: the
// texel's samples averaged) instead of the 2D engine's blit of the region, which plume deko3d fences with full barriers
// (the 3D engine idle around it). WWE 2K14 resolves its 4x main scene as four 320-wide strips a frame. Same format both
// sides, 2D level 0, slice 0; 'rect' is the source rect and (host_x, host_y) its place in the destination, host pixels.
bool DrawResolveMS(HostSurface *surface, HostTexture *dest, const plume::RenderRect &rect, uint32_t host_x,
                   uint32_t host_y) {
  auto &s = State();
  if (!s.resolve_ms_ps || !dest->texture || !dest->render_target || dest->host_format != surface->format ||
      dest->dimension != TextureDimension::Tex2D || dest->stacked)
    return false;
  switch (surface->format) {  // unsigned-normalised and float formats: the average is a value of the format
  case plume::RenderFormat::R8G8B8A8_UNORM:
  case plume::RenderFormat::B8G8R8A8_UNORM:
  case plume::RenderFormat::R16G16B16A16_UNORM:
  case plume::RenderFormat::R16G16B16A16_FLOAT:
  case plume::RenderFormat::R16G16_UNORM:
  case plume::RenderFormat::R8G8_UNORM:
  case plume::RenderFormat::R8_UNORM:
  case plume::RenderFormat::R16_UNORM:
  case plume::RenderFormat::R16_FLOAT:
  case plume::RenderFormat::R16G16_FLOAT:
  case plume::RenderFormat::R32_FLOAT:
  case plume::RenderFormat::R32G32_FLOAT:
  case plume::RenderFormat::R32G32B32A32_FLOAT:
    break;
  default:
    return false;
  }
  const uint32_t samples = uint32_t(surface->samples);
  const uint32_t source_slot = SurfaceSampleSlotLocked(surface);
  if (source_slot == kInvalidDescriptor || samples < 2)
    return false;
  auto &pipeline = s.resolve_ms_pipelines[uint32_t(surface->format)];
  if (!pipeline) {
    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = s.utility_layout.get();
    desc.vertexShader = s.present_vs.get();
    desc.pixelShader = s.resolve_ms_ps.get();
    desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = plume::RenderCullMode::NONE;
    desc.renderTargetCount = 1;
    desc.renderTargetFormat[0] = surface->format;
    desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
    desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
    pipeline = s.device->createGraphicsPipeline(desc);
    if (!pipeline)
      return false;
    pipeline->setName("renut resolve multisampled");
  }
  if (!dest->copy_framebuffer) {
    const plume::RenderTexture *targets[] = {dest->texture.get()};
    dest->copy_framebuffer = s.device->createFramebuffer(plume::RenderFramebufferDesc(targets, 1));
    if (!dest->copy_framebuffer)
      return false;
  }
  plume::RenderCommandList *cmd = s.command_list;
  TransitionSurfaceLocked(surface, plume::RenderTextureLayout::SHADER_READ);
  TransitionTextureLocked(dest, plume::RenderTextureLayout::COLOR_WRITE);
  cmd->setFramebuffer(dest->copy_framebuffer.get());
  cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(dest->alloc_width), float(dest->alloc_height)));
  cmd->setScissors(plume::RenderRect(int32_t(host_x), int32_t(host_y), int32_t(host_x) + (rect.right - rect.left),
                                     int32_t(host_y) + (rect.bottom - rect.top)));
  cmd->setGraphicsPipelineLayout(s.utility_layout.get());
  cmd->setPipeline(pipeline.get());
  cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
  cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 1);
  UtilityPush push{};
  push.scale[0] = push.scale[1] = 1.0f;
  push.translate[0] = float(rect.left - int32_t(host_x));
  push.translate[1] = float(rect.top - int32_t(host_y));
  push.texture_index = source_slot;
  push.sampler_index = samples;  // resolve_ms_ps: the sample count
  cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  cmd->drawInstanced(3, 1, 0, 0);
  banjo::renut_gpu::CountDrawnResolve();
  g_bound.framebuffer = nullptr;
  g_bound.pipeline = nullptr;
  g_bound.layout = false;
  g_bound.viewport_set = false;
  return true;
}

// The resolve's copy as ResolveStateLocked makes it for a single-sampled source, 'rect' of the source (host pixels) to
// (host_x, host_y) of level 0: drawn (deko3d) or copied, then the destination's host levels.
void CopyColourResolveLocked(HostSurface *surface, HostTexture *dest, const plume::RenderRect &rect, uint32_t host_x,
                             uint32_t host_y, uint32_t slice, uint32_t z) {
  plume::RenderCommandList *cmd = State().command_list;
  g_bound.framebuffer = nullptr;
  ResolveSplitMark(IsDeko3D() && banjo::renut_gpu::DrawResolvesOn() && slice == 0 && z == 0 ? "colour (draw path)"
                                                                                           : "colour (copy engine)",
                   surface, dest, uint32_t(rect.right - rect.left), uint32_t(rect.bottom - rect.top));
  if (IsDeko3D() && banjo::renut_gpu::DrawResolvesOn() && slice == 0 && z == 0 &&
      DrawResolveCopy(surface, dest, rect, host_x, host_y)) {
    // banjo-nx (2026-10-18): drawn, not copied (deko3d).
  } else {
    // wwe2k14 (2026-11-13, wwe2k14_heavy_scene_scale): the copy engine cannot stretch: this one copy is of the scaled
    // part as it is (one wrong frame), and the scene goes back to full size for a while.
    if (heavy::g_stretch.on && heavy::g_stretch.source == surface)
      HeavyFailedLocked("a colour resolve of the scaled scene could not be drawn");
    TransitionSurfaceLocked(surface, plume::RenderTextureLayout::COPY_SOURCE);
    TransitionTextureLocked(dest, plume::RenderTextureLayout::COPY_DEST);
    const plume::RenderBox box(rect.left, rect.top, rect.right, rect.bottom);
    cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(dest->texture.get(), 0, slice),
                           plume::RenderTextureCopyLocation::Subresource(surface->texture.get()), host_x, host_y, z,
                           &box);
  }
  TransitionTextureLocked(dest, plume::RenderTextureLayout::SHADER_READ);
  if (!dest->extra_levels)
    return;
  const plume::RenderRect dest_rect(int32_t(host_x), int32_t(host_y), int32_t(host_x) + (rect.right - rect.left),
                                    int32_t(host_y) + (rect.bottom - rect.top));
  if (LazyResolveMipsOn()) {
    // sa2-nx (2026-10-28, sa2_renut_lazy_resolve_mips): made where they are read (FlushResolveMipsLocked). The
    // texture memos and the chain's reused texture words skip BindTextureLocked while g_texture_epoch holds: the first
    // pending region bumps it, so the next draw that samples the texture binds it (any bind since makes the levels,
    // so one still pending has had none).
    const plume::RenderRect &p = dest->mips_rect;
    if (dest->mips_pending) {
      dest->mips_rect = plume::RenderRect(std::min(p.left, dest_rect.left), std::min(p.top, dest_rect.top),
                                          std::max(p.right, dest_rect.right), std::max(p.bottom, dest_rect.bottom));
    } else {
      dest->mips_rect = dest_rect;
      dest->mips_pending = true;
      ++g_texture_epoch;
    }
  } else {
    UpdateResolveMipsLocked(dest, dest_rect);
    // The draw path binds its own layout, pipeline and viewport again.
    g_bound.pipeline = nullptr;
    g_bound.layout = false;
    g_bound.viewport_set = false;
  }
}

// The whole source as the hand-over resolve read it, in host pixels of the destination's level 0.
plume::RenderRect WholeHostRect(const HostSurface &s, const HostTexture &d) {
  plume::RenderRect rect = ScaleRect(plume::RenderRect(0, 0, int32_t(s.width), int32_t(s.height)), s.scale);
  rect.right = std::min(rect.right, rect.left + int32_t(d.alloc_width));
  rect.bottom = std::min(rect.bottom, rect.top + int32_t(d.alloc_height));
  return rect;
}

// The copy left out, into the destination's own texture, from where its content is (the target's image, unchanged,
// or the held image).
bool ColourMaterialiseLocked(HostTexture &d) {
  ++g_texture_epoch;
  if (HostSurface *source = d.colour_from) {
    const bool same = source->texture && source->generation == d.colour_generation &&
                      source->writes == d.colour_writes;
    ColourUnhandLocked(d);
    if (!same) {
      banjo::renut_gpu::CountHandOver(5);  // lost: the target changed without a bind (none expected)
      return false;
    }
    g_split_why = "materialise";  // wwe2k14_gpu_resolve_split
    CopyColourResolveLocked(source, &d, WholeHostRect(*source, d), 0, 0, 0, 0);
    g_split_why = "resolve";
    return true;
  }
  if (!d.colour_held || !d.colour_current)
    return false;
  // The held image as the target it was taken from, for the copy.
  DepthImage &held = *d.colour_held;
  HostSurface image;
  image.width = d.width;
  image.height = d.height;
  image.scale = d.scale;
  image.depth = false;
  image.format = held.format;
  image.samples = held.samples;
  image.format_word = held.format_word;
  SwapDepthImageLocked(image, held);
  CopyColourResolveLocked(&image, &d, WholeHostRect(image, d), 0, 0, 0, 0);
  SwapDepthImageLocked(image, held);
  ColourDropHeldLocked(d);
  return true;
}

// A resolve into 'd' left in the target's image when it can be (true). Otherwise (false: the caller copies) a
// destination still holding other content gets it first when the resolve does not cover it.
// wwe2k14 (2026-11-06, resolve copies): wwe2k14_resolve_census > 0 counts the colour resolves the hand-over refuses,
// by source, destination, rect and slice, with the failed conditions, and logs them every that many frames
// ([rescensus], most frequent first): which copies are left and why.
REXCVAR_DEFINE_INT32(wwe2k14_resolve_census, 0, "WWE2K14",
                     "Colour resolves the hand-over refuses, counted with the reason, logged every this many frames "
                     "(0 = off)");
struct ResolveCensusEntry {
  uint64_t count = 0;
  std::string desc;
};
static void ResolveCensusLocked(const HostSurface *s, const HostTexture *d, const ClearRect &src, i32 dest_x,
                                i32 dest_y, u32 slice, u32 z, bool whole) {
  static const int every = REXCVAR_GET(wwe2k14_resolve_census);
  if (every <= 0)
    return;
  static std::unordered_map<uint64_t, ResolveCensusEntry> census;
  static uint64_t last_dump = 0;
  uint64_t key = s->guest_va ^ (uint64_t(d->guest_va) << 32);
  for (int64_t v : {int64_t(src.x1), int64_t(src.y1), int64_t(src.x2), int64_t(src.y2), int64_t(dest_x),
                    int64_t(dest_y), int64_t(slice), int64_t(z)})
    key = key * 0x100000001B3ull ^ uint64_t(v);
  ResolveCensusEntry &e = census[key];
  if (!e.count++) {
    std::string why;
    auto need = [&](bool ok, const char *name) {
      if (!ok)
        why += std::string(why.empty() ? "" : ",") + name;
    };
    need(whole, "part");
    need(slice == 0 && z == 0, "slice");
    need(s->samples == plume::RenderSampleCount::COUNT_1, "msaa");
    need(d->width == s->width && d->height == s->height, "size");
    need(d->scale == s->scale, "scale");
    need(d->host_format == s->format && d->view_desc.format == s->format, "format");
    need(d->dimension == TextureDimension::Tex2D && !d->stacked, "dim");
    need(d->mip_levels == 1 + d->extra_levels, "levels");
    need(!d->words, "words");
    e.desc = fmt::format("{:08X} {}x{} f{} s{} -> {:08X} {}x{} f{}/{} dim {} lv {}+{} | rect ({},{})-({},{}) at ({},{}) "
                         "slice {} z {} | {}",
                         s->guest_va, s->width, s->height, u32(s->format), u32(s->samples), d->guest_va, d->width,
                         d->height, u32(d->host_format), u32(d->view_desc.format), u32(d->dimension), d->mip_levels,
                         d->extra_levels, src.x1, src.y1, src.x2, src.y2, dest_x, dest_y, slice, z, why);
  }
  const uint64_t frame = TextureFrameLocked();
  if (frame >= last_dump + uint64_t(every)) {
    std::vector<const ResolveCensusEntry *> all;
    for (auto &[k, v] : census)
      all.push_back(&v);
    std::sort(all.begin(), all.end(), [](auto *a, auto *b) { return a->count > b->count; });
    const double frames = double(frame - last_dump);
    RGPU_INFO("[rescensus] frame {}: {} distinct refused colour resolves over {} frames", frame, all.size(),
              frame - last_dump);
    for (size_t i = 0; i < all.size() && i < 40; ++i)
      RGPU_INFO("[rescensus]   {:.2f}/frame  {}", double(all[i]->count) / frames, all[i]->desc);
    census.clear();
    last_dump = frame;
  }
}

bool ColourHandOverResolveLocked(HostSurface *s, HostTexture *d, const ClearRect &src, i32 dest_x, i32 dest_y,
                                 u32 slice, u32 z) {
  const bool whole = src.x1 == 0 && src.y1 == 0 && src.x2 == int32_t(s->width) && src.y2 == int32_t(s->height) &&
                     dest_x == 0 && dest_y == 0;
  // wwe2k14 (2026-11-13, wwe2k14_heavy_scene_scale): not for the scaled scene (drawn stretched instead).
  static const uint64_t min_texels = uint64_t(std::max(REXCVAR_GET(wwe2k14_handover_min_texels), 0));
  const bool can = !heavy::g_no_handover && ColourHandOverOn() && whole && slice == 0 && z == 0 && s->texture &&
                   uint64_t(d->width) * d->height >= min_texels &&  // wwe2k14 (2026-11-20): not the 1x1 wetness maps
                   !s->depth &&
                   s->samples == plume::RenderSampleCount::COUNT_1 && d->texture && d->width == s->width &&
                   d->height == s->height && d->scale == s->scale && d->alloc_width == s->scale.Size(s->width) &&
                   d->alloc_height == s->scale.Size(s->height) && d->host_format == s->format &&
                   d->view_desc.format == s->format && d->dimension == TextureDimension::Tex2D && !d->stacked &&
                   d->mip_levels == 1 + d->extra_levels && !d->words;  // one guest level (and its host levels)
  if (!can) {
    if (!s->depth)
      ResolveCensusLocked(s, d, src, dest_x, dest_y, slice, z, whole);
    if (d->colour_from || d->colour_current) {
      const bool covers = dest_x == 0 && dest_y == 0 && slice == 0 && z == 0 &&
                          src.x2 - src.x1 >= int32_t(d->width) && src.y2 - src.y1 >= int32_t(d->height);
      if (covers) {
        ColourUnhandLocked(*d);
        ColourDropHeldLocked(*d);
      } else {
        ColourMaterialiseLocked(*d);
      }
    }
    return false;
  }
  ColourUnhandLocked(*d);  // what it held is overwritten
  ColourDropHeldLocked(*d);
  d->mips_pending = false;  // its own texture's levels are of content it no longer has; the copy, if made, makes them
  d->colour_from = s;
  d->colour_generation = s->generation;
  d->colour_writes = s->writes;
  ++s->handed;
  g_colour_handed.push_back(d);
  ++g_texture_epoch;
  banjo::renut_gpu::CountHandOver(0);
  return true;
}

void ColourHandOverBeforeBindLocked(HostSurface *surface, bool take) {
  if (!surface || !surface->handed)
    return;
  std::vector<HostTexture *> holders;
  for (HostTexture *d : g_colour_handed)
    if (d->colour_from == surface)
      holders.push_back(d);
  if (take) {
    // The destinations whose content is the image as it is: they take it. The image swapped in for the target: one
    // they held before that none holds content in now, else a new one.
    std::vector<HostTexture *> current;
    for (HostTexture *d : holders)
      if (surface->texture && surface->generation == d->colour_generation && surface->writes == d->colour_writes)
        current.push_back(d);
    std::shared_ptr<DepthImage> image;
    const uint32_t w = surface->scale.Size(surface->width), h = surface->scale.Size(surface->height);
    for (HostTexture *d : current) {
      const std::shared_ptr<DepthImage> &x = d->colour_held;
      if (x && x->current_holders == 0 && x->texture && x->host_width == w && x->host_height == h &&
          x->format == surface->format && x->samples == surface->samples) {
        image = x;
        break;
      }
    }
    if (!image && !current.empty()) {
      image = std::make_shared<DepthImage>();
      if (!MakeColourImageLocked(*surface, *image))
        image.reset();
    }
    if (image) {
      SwapDepthImageLocked(*surface, *image);
      for (HostTexture *d : current) {
        ColourUnhandLocked(*d);
        ColourDropHeldLocked(*d);
        if (d->colour_held != image) {
          ColourReleaseHeldLocked(*d);
          d->colour_held = image;
        }
        d->colour_current = true;
        ++image->current_holders;
      }
      ++g_texture_epoch;
      banjo::renut_gpu::CountHandOver(2);
    }
  }
  // Any other (or all, for a bind for draws): copied now, from the image still unchanged.
  for (HostTexture *d : holders)
    if (d->colour_from == surface)
      ColourMaterialiseLocked(*d);
}

void ColourHandOverBeforeRetireLocked(HostSurface *surface) {
  if (surface)
    DropStripClearsLocked(surface);  // wwe2k14_strip_handover: the target goes, and what was to be cleared with it
  if (!surface || !surface->handed)
    return;
  const bool list = Video::EnsureCommandListLocked();
  std::vector<HostTexture *> holders;
  for (HostTexture *d : g_colour_handed)
    if (d->colour_from == surface)
      holders.push_back(d);
  for (HostTexture *d : holders) {
    if (list) {
      ColourMaterialiseLocked(*d);
    } else {
      ColourUnhandLocked(*d);
      banjo::renut_gpu::CountHandOver(5);
    }
  }
}

void ColourHandOverBeforeReadLocked(HostTexture &d) {
  if (!d.colour_from && !d.colour_current)
    return;
  // Its host levels are made from its own texture's level 0; a draw into the target cannot sample its image.
  bool copy = d.extra_levels != 0;
  if (d.colour_from && g_handover_targets) {
    for (uint32_t i = 0; i < g_handover_targets->color_count; ++i)
      copy |= g_handover_targets->colors[i] == d.colour_from;
  }
  if (d.colour_from && (!d.colour_from->texture || d.colour_from->generation != d.colour_generation ||
                        d.colour_from->writes != d.colour_writes))
    copy = true;  // counted as lost by the materialise
  if (copy)
    ColourMaterialiseLocked(d);
}

uint32_t ColourHandOverSlotLocked(HostTexture &d, const plume::RenderComponentMapping &mapping, BindEffects *fx) {
  if (HostSurface *source = d.colour_from) {
    const uint32_t slot =
        DepthImageViewSlotLocked(source->texture.get(), source->format, source->handover_views, mapping);
    if (slot == kInvalidDescriptor) {
      ColourMaterialiseLocked(d);
      return UINT32_MAX;
    }
    TransitionSurfaceLocked(source, plume::RenderTextureLayout::SHADER_READ);
    if (fx)
      fx->handover_surface = source;
    banjo::renut_gpu::CountHandOver(1);
    return slot;
  }
  if (!d.colour_held || !d.colour_current)
    return UINT32_MAX;
  DepthImage &image = *d.colour_held;
  const uint32_t slot = DepthImageViewSlotLocked(image.texture.get(), image.format, image.views, mapping);
  if (slot == kInvalidDescriptor) {
    ColourMaterialiseLocked(d);
    return UINT32_MAX;
  }
  TransitionDepthImageLocked(image, plume::RenderTextureLayout::SHADER_READ);
  if (fx)
    fx->handover_image = &image;
  banjo::renut_gpu::CountHandOver(1);
  return slot;
}

void ColourHandOverForgetLocked(HostTexture &d) {
  ColourUnhandLocked(d);
  ColourReleaseHeldLocked(d);
}

// banjo-nx (2026-10-19, banjo_renut_resolve_skip): what a resolve wrote into its destination: the source surface (its
// identity, rebuilds and writes), the rectangle and the place. Never 0.
static uint64_t ResolveSignature(const HostSurface *surface, const ClearRect &src, i32 dest_x, i32 dest_y,
                                 u32 level, u32 slice) {
  uint64_t h = 0xcbf29ce484222325ull;
  auto mix = [&h](uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0x100000001b3ull;
  };
  mix(uint64_t(uintptr_t(surface)));
  mix(surface->generation);
  mix(surface->writes);
  mix(surface->format_word);
  mix(uint64_t(uint32_t(src.x1)) | uint64_t(uint32_t(src.y1)) << 32);
  mix(uint64_t(uint32_t(src.x2)) | uint64_t(uint32_t(src.y2)) << 32);
  mix(uint64_t(uint32_t(dest_x)) | uint64_t(uint32_t(dest_y)) << 32);
  mix(uint64_t(level) | uint64_t(slice) << 32);
  return h ? h : 1;
}

void ResolveStateLocked(const u8 *device_state, u32 flags, const ClearRect *source_rect,
                        u32 dest_texture_va, const d3d::TextureFetchConstant *dest_format,
                        i32 dest_x, i32 dest_y, u32 dest_level, u32 dest_slice,
                        const float clear_color[4], float clear_depth, u32 clear_stencil) {
  auto &s = State();
  static const uint32_t kProfileLabel = gpu_profile::Label("resolves");
  gpu_profile::Mark(s, kProfileLabel);
  // Pending memexport results stay on the GPU: a resolve writes host textures
  // only, and a clear reads no memory.
  if (!Video::EnsureCommandListLocked())
    return;
  SyncBound(s);
  const GuestDevice device(device_state);
  if (!device.valid())
    return;
  if (dest_texture_va && dest_format)  // wwe2k14 (2026-11-11, wwe2k14_header_by_base_memo): through the mirror
    NoteHeaderByBase(TextureFetch::FromHeader(*dest_format).BasePage(), dest_texture_va);

  const u32 source = flags & 7;
  const u32 source_va = source == 4 ? device.U32(d3d::kDeviceOffsetDepthStencil)
                                    : device.U32(d3d::kDeviceOffsetRenderTargets + source * 4);
  HostSurface *surface = GetHostSurfaceLocked(source_va);
  // wwe2k14 (2026-11-20, the dark managers): resolves into a destination of one texel (the characters' wetness maps
  // when they have none), logged a few times.
  if (dest_texture_va && dest_format && surface) {
    const TextureFetch df = TextureFetch::FromHeader(*dest_format);
    static uint32_t tiny_logged = 0;
    if (df.dword[2] == 0 && tiny_logged < 24) {
      ++tiny_logged;
      const ClearRect r = source_rect ? *source_rect : ClearRect{0, 0, -1, -1};
      RGPU_INFO("[tinyres] {} {:08X} ({}x{} fmt {}) -> {:08X} (fmt {} page {:05X}) rect ({},{})-({},{}) at ({},{}) flags "
                "{:X} clear colour {} {} {} {} depth {} stencil {}",
                surface->depth ? "depth" : "colour", source_va, surface->width, surface->height, u32(surface->format),
                dest_texture_va, u32(df.Format()), df.BasePage(), r.x1, r.y1, r.x2, r.y2, dest_x, dest_y, flags,
                clear_color ? clear_color[0] : -1.f, clear_color ? clear_color[1] : -1.f,
                clear_color ? clear_color[2] : -1.f, clear_color ? clear_color[3] : -1.f, clear_depth, clear_stencil);
    }
  }
  // wwe2k14 (2026-11-20, the dark managers): every resolve whose destination's base lies in a window of guest memory.
  if (static const int64_t watch_lo = REXCVAR_GET(wwe2k14_resolve_watch_lo),
      watch_hi = REXCVAR_GET(wwe2k14_resolve_watch_hi);
      watch_hi > watch_lo && dest_format) {
    const TextureFetch df = TextureFetch::FromHeader(*dest_format);
    const int64_t base = int64_t(df.BasePage()) << 12;
    if (base >= watch_lo && base < watch_hi) {
      const ClearRect r = source_rect ? *source_rect : ClearRect{0, 0, -1, -1};
      RGPU_INFO("[reswatch] {} {:08X} ({}x{} fmt {}) -> va {:08X} base {:08X} fetch {:08X} {:08X} {:08X} rect ({},{})-({},{}) "
                "at ({},{}) level {} slice {} flags {:X}",
                surface ? (surface->depth ? "depth" : "colour") : "none", source_va, surface ? surface->width : 0,
                surface ? surface->height : 0, surface ? u32(surface->format) : 0, dest_texture_va, u32(base),
                df.dword[0], df.dword[1], df.dword[2], r.x1, r.y1, r.x2, r.y2, dest_x, dest_y, dest_level, dest_slice,
                flags);
    }
  }
  if (banjo::renut_gpu::ResolveTraceOn() && surface) {
    const ClearRect r = source_rect ? *source_rect : ClearRect{0, 0, -1, -1};
    RGPU_INFO("[trace] resolve {} {:08X} ({}x{} fmt {} samples {}) -> texture {:08X} at ({},{}) level {} slice {}, "
              "rect ({},{})-({},{}), flags {:X} ({}{})",
              surface->depth ? "depth" : "colour", source_va, surface->width, surface->height, u32(surface->format),
              u32(surface->samples), dest_texture_va, dest_x, dest_y, dest_level, dest_slice, r.x1, r.y1, r.x2, r.y2,
              flags, (flags & 0x100) ? "clear colour after " : "", (flags & 0x200) ? "clear depth after" : "");
  }
  plume::RenderCommandList *cmd = s.command_list;
  static uint32_t depth_logged = 0;
  bool strip_clear_held = false;  // wwe2k14_strip_handover
  // wwe2k14 (2026-11-13, wwe2k14_heavy_scene_scale): a target holding the scaled scene is copied stretched to the full
  // destination (no hand-over, no strip run); the resolve's signature tells the two apart.
  uint32_t content_width = 0, content_height = 0;
  const bool stretch = dest_texture_va && HeavyStretchLocked(surface, content_width, content_height);
  const HeavyStretchScope stretch_scope(stretch, surface, content_width, content_height);
  const auto signature = [&](const ClearRect &r) {
    const uint64_t sig = ResolveSignature(surface, r, dest_x, dest_y, dest_level, dest_slice);
    // A previously resolved target can survive a scale change. Its cached copy
    // must describe the source content's size, not just "scaled" versus full.
    return stretch ? ((sig ^ 0x9E3779B97F4A7C15ull ^
                       (uint64_t(content_width) << 32) ^ content_height) | 1) : sig;
  };

  // The source rect within the target and the destination level.
  auto fit = [&](const HostTexture *dest, ClearRect &src) {
    const uint32_t level_w = std::max(1u, dest->width >> dest_level);
    const uint32_t level_h = std::max(1u, dest->height >> dest_level);
    src = source_rect ? *source_rect : ClearRect{0, 0, int32_t(level_w), int32_t(level_h)};
    src.x1 = std::clamp(src.x1, 0, int32_t(surface->width));
    src.y1 = std::clamp(src.y1, 0, int32_t(surface->height));
    src.x2 = std::clamp(src.x2, src.x1, int32_t(surface->width));
    src.y2 = std::clamp(src.y2, src.y1, int32_t(surface->height));
    dest_x = std::clamp(dest_x, 0, int32_t(level_w));
    dest_y = std::clamp(dest_y, 0, int32_t(level_h));
    src.x2 = std::min(src.x2, src.x1 + int32_t(level_w) - dest_x);
    src.y2 = std::min(src.y2, src.y1 + int32_t(level_h) - dest_y);
    return src.x2 > src.x1 && src.y2 > src.y1;
  };

  if (surface && dest_texture_va) {
    if (surface->depth) {
      HostTexture *dest =
          dest_level == 0 && dest_slice == 0
              ? GetDepthResolveTextureLocked(dest_texture_va, surface->scale, dest_format)
              : nullptr;
      ClearRect src;
      if (!dest) {
        if (LogLimited(depth_logged, 2)) {
          RGPU_WARN("Depth resolve into {:08X} (level {}, slice {}) not done", dest_texture_va,
                    dest_level, dest_slice);
        }
      } else if (fit(dest, src)) {
        // banjo-nx (2026-10-19, banjo_renut_resolve_skip): the same resolve of an unchanged source is in dest already.
        const uint64_t sig = signature(src);
        // banjo-nx (2026-10-19, banjo_renut_depth_words_lazy): the words only where something reads them (or while
        // probing a new destination).
        const bool lazy = banjo::renut_gpu::DepthWordsLazyOn();
        const bool words = !lazy || dest->words_wanted || dest->words_probe < kDepthWordsProbe;
        // wwe2k14 (2026-11-10, wwe2k14_strip_handover): a run of strips, handed over whole at its first one.
        const bool strip = !stretch && StripOn() && !(flags & 0x300) && src.y1 == 0 &&
                           src.y2 == int32_t(surface->height) &&
                           dest_x == src.x1 && dest_y == 0 && dest->width == surface->width &&
                           dest->height == surface->height && src.x2 - src.x1 < int32_t(surface->width);
        const bool held = dest->handed_from == surface && surface->generation == dest->handed_generation &&
                          surface->writes == dest->handed_writes;
        if (StripOn())
          StripReportLocked(surface, dest, src, dest_x, dest_y, flags, strip, "depth");
        const StripStep step = StripStepLocked(surface, dest, src, strip, held, false);
        const ClearRect whole_src{0, 0, int32_t(surface->width), int32_t(surface->height)};
        bool started = false;
        if (step == StripStep::Start) {
          started = !words && HandOverResolveLocked(surface, dest, whole_src, 0, 0, words);
          ++g_strip_counts[started ? 0 : 5];
          if (started) {
            src = whole_src;
            dest_x = dest_y = 0;
          }
        }
        if (step == StripStep::Skip) {
          ++g_strip_counts[1];  // in the image the destination holds
        } else if (banjo::renut_gpu::ResolveSkipOn() && dest->resolve_signature == sig) {
          banjo::renut_gpu::CountSkippedResolve(true);
        } else if (started || HandOverResolveLocked(surface, dest, src, dest_x, dest_y, words) ||
                   ResolveDepth(surface, dest, src, dest_x, dest_y, words)) {
          dest->resolve_signature = sig;
          dest->words_current = words;
          if (!dest->words_wanted && dest->words_probe < kDepthWordsProbe)
            ++dest->words_probe;
          if (!words)
            banjo::renut_gpu::CountLazyWords(0);
          dest->last_source_generation = surface->generation;
          dest->last_source_writes = surface->writes;
          dest->last_src[0] = src.x1;
          dest->last_src[1] = src.y1;
          dest->last_src[2] = src.x2;
          dest->last_src[3] = src.y2;
          dest->last_dest_x = dest_x;
          dest->last_dest_y = dest_y;
        } else {
          dest->resolve_signature = 0;
        }
      }
    } else if (HostTexture *dest = GetResolveTextureLocked(dest_texture_va, surface->format,
                                                           surface->scale, dest_format)) {
      ClearRect src;
      // A volume's slices are depth; stacked textures and cubes have layers.
      const bool volume = dest->dimension == TextureDimension::Tex3D && !dest->stacked;
      const uint32_t slice = volume ? 0 : dest_slice;
      const uint32_t z = volume ? dest_slice : 0;
      const bool fits = fit(dest, src);
      const uint64_t sig = fits ? signature(src) : 0;
      if (dest->depth == 6 && dest->dimension == TextureDimension::Cube) {
        static int cube_logged = 0;
        if (REXCVAR_GET(wwe2k14_bind_log) > 0 && cube_logged < 80) {
          ++cube_logged;
          RGPU_INFO("[cuberes] {:08X} ({}x{} fmt {} scale {}) -> {:08X} slice {} at ({},{}) rect ({},{})-({},{}) fits {} "
                    "sig {} | {}",
                    source_va, surface->width, surface->height, u32(surface->format), surface->scale.Coord(1000),
                    dest_texture_va, dest_slice, dest_x, dest_y, src.x1, src.y1, src.x2, src.y2, fits,
                    fits && dest->resolve_signature == sig, TakeViewportLog());
        }
      }
      if (fits && banjo::renut_gpu::ResolveSkipOn() && dest->resolve_signature == sig) {
        // banjo-nx (2026-10-19, banjo_renut_resolve_skip): the same resolve of an unchanged source is in dest already.
        banjo::renut_gpu::CountSkippedResolve(false);
      } else if (fits) {
        dest->resolve_signature = sig;
        g_bound.framebuffer = nullptr;
        // The destination is of the surface's scale.
        plume::RenderRect rect =
            ScaleRect(plume::RenderRect(src.x1, src.y1, src.x2, src.y2), surface->scale);
        const uint32_t host_x = uint32_t(surface->scale.Coord(dest_x));
        const uint32_t host_y = uint32_t(surface->scale.Coord(dest_y));
        // At a fractional scale the source rect, rounded at its own edges, can
        // pass the destination's host size by a texel.
        rect.right = std::min(rect.right, rect.left + int32_t(dest->alloc_width - host_x));
        rect.bottom = std::min(rect.bottom, rect.top + int32_t(dest->alloc_height - host_y));
        const plume::RenderRect dest_rect(int32_t(host_x), int32_t(host_y),
                                          int32_t(host_x) + (rect.right - rect.left),
                                          int32_t(host_y) + (rect.bottom - rect.top));
        const bool multisampled = surface->samples != plume::RenderSampleCount::COUNT_1;
        // sa2-nx (2026-10-28, sa2_renut_colour_handover): left in the target's image, or (single-sampled)
        // copied as before (CopyColourResolveLocked: drawn or copied, then the host levels).
        // wwe2k14 (2026-11-10, wwe2k14_strip_handover): a run of strips, handed over whole at its first one.
        const bool strip = !stretch && StripOn() && !multisampled && slice == 0 && z == 0 && dest_level == 0 &&
                           src.y1 == 0 &&
                           src.y2 == int32_t(surface->height) && dest_x == src.x1 && dest_y == 0 &&
                           dest->width == surface->width && dest->height == surface->height &&
                           src.x2 - src.x1 < int32_t(surface->width);
        const bool held = dest->colour_from == surface && surface->generation == dest->colour_generation &&
                          surface->writes == dest->colour_writes;
        if (StripOn())
          StripReportLocked(surface, dest, src, dest_x, dest_y, flags, strip, "colour");
        const StripStep step = StripStepLocked(surface, dest, src, strip, held, (flags & 0x100) != 0);
        bool handed;
        if (step == StripStep::Skip) {
          handed = true;  // in the image the destination holds
          ++g_strip_counts[1];
        } else if (step == StripStep::Start) {
          const ClearRect whole_src{0, 0, int32_t(surface->width), int32_t(surface->height)};
          handed = ColourHandOverResolveLocked(surface, dest, whole_src, 0, 0, slice, z);
          ++g_strip_counts[handed ? 0 : 5];
        } else {
          MakeStripClearsLocked(surface);  // read as the game left it
          handed = ColourHandOverResolveLocked(surface, dest, src, dest_x, dest_y, slice, z);
        }
        strip_clear_held = handed && step != StripStep::None;
        if (handed) {
          // banjo::renut_gpu::CountHandOver(0) counted it
        } else if (!multisampled) {
          // wwe2k14 (2026-11-06): the resolve kinds' GPU time apart in the GPU profile.
          static const uint32_t kCubeLabel = gpu_profile::Label("resolves: cube face copies");
          static const uint32_t kCopyLabel = gpu_profile::Label("resolves: colour copies");
          gpu_profile::Mark(s, dest->dimension == TextureDimension::Cube ? kCubeLabel : kCopyLabel);
          CopyColourResolveLocked(surface, dest, rect, host_x, host_y, slice, z);
        } else {
          static const uint32_t kMsaaLabel = gpu_profile::Label("resolves: multisampled");
          gpu_profile::Mark(s, kMsaaLabel);
          if (dest->extra_levels && IsVulkan()) {
            // A destination with host levels takes it through a single-level
            // target (ResolveStagingLocked): plume's Vulkan resolve writes every
            // level of its destination (D3D12's writes level 0 only, and
            // resolves in place below). Without one (device lost) nothing of
            // the resolve lands.
            if (HostTexture *staging = ResolveStagingLocked(dest)) {
              TransitionSurfaceLocked(surface, plume::RenderTextureLayout::RESOLVE_SOURCE);
              TransitionTextureLocked(staging, plume::RenderTextureLayout::RESOLVE_DEST);
              cmd->resolveTextureRegion(staging->texture.get(), host_x, host_y,
                                        surface->texture.get(), &rect);
              TransitionTextureLocked(staging, plume::RenderTextureLayout::COPY_SOURCE);
              TransitionTextureLocked(dest, plume::RenderTextureLayout::COPY_DEST);
              const plume::RenderBox box(dest_rect.left, dest_rect.top, dest_rect.right,
                                         dest_rect.bottom);
              cmd->copyTextureRegion(
                  plume::RenderTextureCopyLocation::Subresource(dest->texture.get(), 0, slice),
                  plume::RenderTextureCopyLocation::Subresource(staging->texture.get()), host_x,
                  host_y, z, &box);
            }
          } else if (IsDeko3D() && banjo::renut_gpu::DrawResolvesOn() && REXCVAR_GET(wwe2k14_draw_resolve_ms) &&
                     slice == 0 && z == 0 && DrawResolveMS(surface, dest, rect, host_x, host_y)) {
            // wwe2k14 (2026-11-06): drawn, not blitted (deko3d).
          } else {
            TransitionSurfaceLocked(surface, plume::RenderTextureLayout::RESOLVE_SOURCE);
            TransitionTextureLocked(dest, plume::RenderTextureLayout::RESOLVE_DEST);
            cmd->resolveTextureRegion(dest->texture.get(), host_x, host_y, surface->texture.get(),
                                      &rect);
          }
          TransitionTextureLocked(dest, plume::RenderTextureLayout::SHADER_READ);
          if (dest->extra_levels && LazyResolveMipsOn()) {
            // sa2-nx (2026-10-28, sa2_renut_lazy_resolve_mips): made where they are read (FlushResolveMipsLocked). The
            // texture memos and the chain's reused texture words skip BindTextureLocked while g_texture_epoch holds: the
            // first pending region bumps it, so the next draw that samples the texture binds it (any bind since makes
            // the levels, so one still pending has had none).
            const plume::RenderRect &p = dest->mips_rect;
            if (dest->mips_pending) {
              dest->mips_rect = plume::RenderRect(std::min(p.left, dest_rect.left), std::min(p.top, dest_rect.top),
                                                  std::max(p.right, dest_rect.right),
                                                  std::max(p.bottom, dest_rect.bottom));
            } else {
              dest->mips_rect = dest_rect;
              dest->mips_pending = true;
              ++g_texture_epoch;
            }
          } else if (dest->extra_levels) {
            UpdateResolveMipsLocked(dest, dest_rect);
            // The draw path binds its own layout, pipeline and viewport again.
            g_bound.pipeline = nullptr;
            g_bound.layout = false;
            g_bound.viewport_set = false;
          }
        }
      }
    }
  }

  // Resolve-and-clear.
  if ((flags & 0x300) && surface && strip_clear_held) {
    // wwe2k14_strip_handover: held back (the clear would bind the target, and the copy be made after all).
    StripClear c;
    c.surface = surface;
    c.rect = ClampRect(source_rect, surface->width, surface->height);
    c.flags = ((flags & 0x100) ? 1u : 0u) | ((flags & 0x200) ? 0x30u : 0u);
    static const float kNoColour[4] = {0, 0, 0, 0};
    std::memcpy(c.color, clear_color ? clear_color : kNoColour, sizeof(c.color));
    c.depth = clear_depth;
    c.stencil = clear_stencil;
    g_strip_clears.push_back(c);
    if (!(++g_strip_counts[2] % 1800))
      RGPU_INFO("[strip] so far: {} runs handed over ({} refused), {} strips not copied, clears: {} held, {} made "
                "after all, {} dropped at a whole clear",
                g_strip_counts[0], g_strip_counts[5], g_strip_counts[1], g_strip_counts[2], g_strip_counts[3],
                g_strip_counts[4]);
  } else if ((flags & 0x300) && surface) {
    Targets t;
    if (surface->depth)
      t.depth = surface;
    else
      t.colors[t.color_count++] = surface;
    t.width = surface->width;
    t.height = surface->height;
    t.scale = surface->scale;
    const plume::RenderRect rect = ClampRect(source_rect, t.width, t.height);
    static const float kBlack[4] = {0, 0, 0, 0};
    const u32 clear_flags = ((flags & 0x100) ? 1u : 0u) | ((flags & 0x200) ? 0x30u : 0u);
    ClearTargets(t, clear_flags, rect, clear_color ? clear_color : kBlack, clear_depth,
                 clear_stencil);
  }
}

bool ReadRenderTargetLocked(const u8 *device_state, u32 source, u32 &width, u32 &height,
                            std::vector<u32> &words) {
  auto &s = State();
  if (!s.target_readback_pipeline || !Video::EnsureCommandListLocked())
    return false;
  SyncBound(s);
  const GuestDevice device(device_state);
  if (!device.valid() || source >= d3d::kMaxRenderTargets)
    return false;
  HostSurface *surface =
      GetHostSurfaceLocked(device.U32(d3d::kDeviceOffsetRenderTargets + source * 4));
  if (!surface || surface->depth || !surface->texture)
    return false;
  MakeStripClearsLocked(surface);  // wwe2k14_strip_handover: read as the game left it
  width = std::min(width, surface->width);
  height = std::min(height, surface->height);
  if (!width || !height)
    return false;
  static const uint32_t kProfileLabel = gpu_profile::Label("render target readback");
  gpu_profile::Mark(s, kProfileLabel);

  // A single-sampled copy of the rect, which the shader reads by its slot.
  const RenderScale scale = surface->scale;
  const plume::RenderRect rect(0, 0, int32_t(scale.Size(width)), int32_t(scale.Size(height)));
  plume::RenderTextureDesc desc = plume::RenderTextureDesc::Texture2D(
      uint32_t(rect.right), uint32_t(rect.bottom), 1, surface->format);
  desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
  std::unique_ptr<plume::RenderTexture> copy = s.device->createTexture(desc);
  if (!TextureCreated(copy.get()))
    return false;
  std::unique_ptr<plume::RenderTextureView> view =
      copy->createTextureView(plume::RenderTextureViewDesc::Texture2D(surface->format));
  const uint64_t bytes = uint64_t(width) * height * 4;
  std::unique_ptr<plume::RenderBuffer> output = s.device->createBuffer(
      plume::RenderBufferDesc::DefaultBuffer(bytes, StorageBufferFlags()));
  std::unique_ptr<plume::RenderBuffer> readback =
      s.device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(bytes));
  std::unique_ptr<plume::RenderDescriptorSet> set = detail::CreateTargetReadbackSet(s);
  const uint32_t slot = view ? Video::AllocateTextureSlotLocked() : kInvalidDescriptor;
  if (!view || !output || !readback || !set || slot == kInvalidDescriptor)
    return false;
  Video::SetTextureSlotLocked(slot, copy.get(), view.get());
  set->setBuffer(0, output.get());

  plume::RenderCommandList *cmd = s.command_list;
  g_bound.framebuffer = nullptr;
  if (surface->samples != plume::RenderSampleCount::COUNT_1) {
    TransitionSurfaceLocked(surface, plume::RenderTextureLayout::RESOLVE_SOURCE);
    cmd->barriers(plume::RenderBarrierStage::COPY,
                  plume::RenderTextureBarrier(copy.get(), plume::RenderTextureLayout::RESOLVE_DEST));
    cmd->resolveTextureRegion(copy.get(), 0, 0, surface->texture.get(), &rect);
  } else {
    TransitionSurfaceLocked(surface, plume::RenderTextureLayout::COPY_SOURCE);
    cmd->barriers(plume::RenderBarrierStage::COPY,
                  plume::RenderTextureBarrier(copy.get(), plume::RenderTextureLayout::COPY_DEST));
    const plume::RenderBox box(rect.left, rect.top, rect.right, rect.bottom);
    cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(copy.get()),
                           plume::RenderTextureCopyLocation::Subresource(surface->texture.get()),
                           0, 0, 0, &box);
  }
  const plume::RenderTextureBarrier read(copy.get(), plume::RenderTextureLayout::SHADER_READ);
  const plume::RenderBufferBarrier write(output.get(), plume::RenderBufferAccess::WRITE);
  cmd->barriers(plume::RenderBarrierStage::COMPUTE, &write, 1, &read, 1);
  cmd->setComputePipelineLayout(s.target_readback_layout.get());
  cmd->setPipeline(s.target_readback_pipeline.get());
  cmd->setComputeDescriptorSet(s.texture_set.get(), 0);
  cmd->setComputeDescriptorSet(set.get(), 1);
  TargetReadbackPush push{};
  push.texture_index = slot;
  push.width = width;
  push.height = height;
  push.scale_numerator = RenderScale::kNumerators[scale.code];
  push.scale_denominator = RenderScale::kDenominators[scale.code];
  cmd->setComputePushConstants(0, &push, 0, sizeof(push));  // banjo-nx: the size (the record worker copies it)
  cmd->dispatch((width + 7) / 8, (height + 7) / 8, 1);
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderBufferBarrier(output.get(), plume::RenderBufferAccess::READ));
  cmd->copyBufferRegion(plume::RenderBufferReference(readback.get()),
                        plume::RenderBufferReference(output.get()), bytes);
  // The compute pipeline replaced the graphics one (D3D12), and the barriers
  // ended any render pass.
  g_bound.pipeline = nullptr;
  g_bound.layout = false;

  detail::SubmitAndWaitLocked(s);
  bool read_back = false;
  if (const auto *data = static_cast<const u32 *>(readback->map())) {
    words.assign(data, data + size_t(width) * height);
    readback->unmap();
    read_back = true;
  }
  Video::FreeTextureSlotLocked(slot);
  Video::RetireLocked(std::move(view));
  Video::RetireLocked(std::move(copy));
  Video::RetireLocked(std::move(set));
  Video::RetireLocked(std::move(output));
  Video::RetireLocked(std::move(readback));
  return read_back;
}

bool FrontBufferWrittenLocked(u32 texture_va) {
  const HostTexture *texture = FindHostTextureLocked(texture_va);
  return texture && texture->texture && texture->gpu_written;
}

PresentImage FrontBufferImageLocked(u32 texture_va) {
  PresentImage image;
  HostTexture *texture = FindHostTextureLocked(texture_va);
  if (!texture || !texture->texture || texture->slot == UINT32_MAX)
    return image;
  image.texture = texture->texture.get();
  image.layout = &texture->layout;
  image.descriptor = texture->slot;
  image.width = texture->alloc_width;
  image.height = texture->alloc_height;
  image.source_width = texture->scale.Size(texture->width);
  image.source_height = texture->scale.Size(texture->height);
  // sa2-nx (2026-10-28, sa2_renut_colour_handover): its content where it is: the target's image (unchanged since the
  // resolve) or the image it took, through a view with its own view's mapping. Its level 0, 1:1, as from its own.
  HostTexture &t = *texture;
  if (HostSurface *source = t.colour_from) {
    if (source->texture && source->generation == t.colour_generation && source->writes == t.colour_writes) {
      const uint32_t slot = DepthImageViewSlotLocked(source->texture.get(), source->format, source->handover_views,
                                                     t.view_desc.componentMapping);
      if (slot != kInvalidDescriptor) {
        image.texture = source->texture.get();
        image.layout = &source->layout;
        image.descriptor = slot;
        return image;
      }
    }
    if (Video::EnsureCommandListLocked())
      ColourMaterialiseLocked(t);
  } else if (t.colour_current && t.colour_held && t.colour_held->texture) {
    DepthImage &held = *t.colour_held;
    const uint32_t slot =
        DepthImageViewSlotLocked(held.texture.get(), held.format, held.views, t.view_desc.componentMapping);
    if (slot != kInvalidDescriptor) {
      image.texture = held.texture.get();
      image.layout = &held.layout;
      image.descriptor = slot;
      return image;
    }
    if (Video::EnsureCommandListLocked())
      ColourMaterialiseLocked(t);
  }
  return image;
}

// banjo-nx (2026-10-19, render-thread proposal 1): see draw.h.
bool GuestRangeCardsClean(const u8 *data, size_t bytes, uint64_t proven) {
  return PagesClean(data, bytes, proven);
}

uint64_t CardsInterval() {
  return g_flush_serial;
}

} // namespace renut::gpu
