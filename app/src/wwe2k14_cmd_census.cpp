// wwe2k14 (2026-11-08): a census of the Direct3D thread's render commands (diagnostic, off by default).
//
// WWE 2K14's main thread fills command buffers that its Direct3D thread interprets one command per call of
// sub_82BB53D0 (r4 -> the cursor: the command's guest address; its first word the opcode, 0-104, through a jump table).
// To decide whether recurring command lists could be compiled once into native draw templates, this records each
// frame's commands (address and first 16 bytes) and compares the frame with the one before it:
//   - same address and same bytes at the same position (the list is at a fixed address and unchanged);
//   - same bytes at the same position (the list repeats, at another address);
//   - commands of the frame, distinct buffer pages, and the opcodes most used.
// The report every wwe2k14_cmd_census seconds ([cmdcensus]). 0: off (the hook only forwards).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <unordered_set>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>
#include <rex/system/xmemory.h>

#include "wwe2k14_stage_prof.h"

REXCVAR_DEFINE_INT32(wwe2k14_cmd_census, 0, "WWE2K14",
                     "Diagnostics: report the Direct3D thread's render commands every this many seconds (0 off)");

extern std::atomic<uint64_t> g_sa2_game_frames;

REX_EXTERN(__imp__sub_82BB53D0);

namespace {

struct Cmd {
  uint32_t addr;
  uint8_t bytes[16];
};

struct Census {
  uint64_t frame = ~0ull;
  std::vector<Cmd> cur, prev;
  uint64_t frames = 0, cmds = 0, same_addr_bytes = 0, same_bytes = 0, same_addr = 0, pages = 0;
  std::array<uint64_t, 128> ops{};
  std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
};
Census g;

void EndFrame(int every_s) {
  auto &c = g;
  if (!c.cur.empty()) {
    const size_t n = c.cur.size();
    std::unordered_set<uint32_t> pages;
    for (size_t i = 0; i < n; ++i) {
      pages.insert(c.cur[i].addr >> 12);
      if (i < c.prev.size()) {
        const bool a = c.cur[i].addr == c.prev[i].addr;
        const bool b = std::memcmp(c.cur[i].bytes, c.prev[i].bytes, 16) == 0;
        c.same_addr_bytes += a && b;
        c.same_bytes += b;
        c.same_addr += a;
      }
    }
    ++c.frames;
    c.cmds += n;
    c.pages += pages.size();
    std::swap(c.cur, c.prev);
    c.cur.clear();
  }
  const auto now = std::chrono::steady_clock::now();
  if (now - c.since < std::chrono::seconds(every_s) || !c.frames || !c.cmds) return;
  std::array<std::pair<uint64_t, int>, 128> top{};
  for (int i = 0; i < 128; ++i) top[i] = {c.ops[i], i};
  std::sort(top.begin(), top.end(), [](auto x, auto y) { return x.first > y.first; });
  const double f = double(c.frames), k = double(c.cmds);
  REXLOG_INFO("[cmdcensus] {} frames: {:.0f} commands a frame in {:.1f} pages; vs the frame before at the same "
              "position: {:.1f} % same address and bytes, {:.1f} % same bytes, {:.1f} % same address; top opcodes "
              "{}:{:.0f} {}:{:.0f} {}:{:.0f} {}:{:.0f} {}:{:.0f} {}:{:.0f} a frame",
              c.frames, k / f, double(c.pages) / f, 100.0 * c.same_addr_bytes / k, 100.0 * c.same_bytes / k,
              100.0 * c.same_addr / k, top[0].second, top[0].first / f, top[1].second, top[1].first / f,
              top[2].second, top[2].first / f, top[3].second, top[3].first / f, top[4].second, top[4].first / f,
              top[5].second, top[5].first / f);
  c.frames = c.cmds = c.same_addr_bytes = c.same_bytes = c.same_addr = c.pages = 0;
  c.ops.fill(0);
  c.since = now;
}

}  // namespace

// One command (its guest address) into the census. wwe2k14_native_cmdplay.cpp's player calls Note and
// stageprof::OnCommand for the commands it runs without this hook, so the census and the stage profile count the same
// commands either way.
namespace wwe2k14::cmdcensus {
bool Active() {
  static const bool on = REXCVAR_GET(wwe2k14_cmd_census) > 0;
  return on;
}
void Note(uint8_t *base, uint32_t addr) {
  static const int every_s = REXCVAR_GET(wwe2k14_cmd_census);
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (frame != g.frame) {
    EndFrame(every_s);
    g.frame = frame;
  }
  Cmd cmd{addr, {}};
  std::memcpy(cmd.bytes, rex::memory::GuestPtr<const uint8_t *>(base, addr), 16);
  g.cur.push_back(cmd);
  uint32_t op;
  std::memcpy(&op, cmd.bytes, 4);
  op = __builtin_bswap32(op);
  ++g.ops[op & 127];
}
}  // namespace wwe2k14::cmdcensus

REX_HOOK_RAW(sub_82BB53D0) {
  if (::wwe2k14::cmdcensus::Active()) [[unlikely]] {
    uint32_t addr;
    std::memcpy(&addr, rex::memory::GuestPtr<const uint8_t *>(base, ctx.r4.u32), 4);
    ::wwe2k14::cmdcensus::Note(base, __builtin_bswap32(addr));
  }
  ::wwe2k14::stageprof::OnCommand();
  __imp__sub_82BB53D0(ctx, base);
}
