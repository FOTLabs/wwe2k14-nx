// Sonic Adventure 2: the ReXGlue application object (paths, GPU plugin choice, analysis aids).

#pragma once

#include "host_small_alloc.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <system_error>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/rex_app.h>
#include <rex/runtime.h>
#include <rex/system/gpu_plugin.h>

#include "cpu/sa2_enhancements.h"
#include "wwe2k14_debug_watch.h"
#include "me/me_native_system.h"
#include "me/sa2_render_mode.h"
#include "profiler/sa2_cpu_profile_pc.h"
#include "sa2_capture.h"
#include "sa2_dlc.h"
#include "sa2_language.h"
#include "sa2_pgo.h"
#include "intro/fotlabs_intro.h"

#if defined(SA2_BUILTIN_CONFIG)
#include "sa2_builtin_config.h"  // generated from app/sa2_switch_defaults.toml (CMake)
#endif
// sa2-nx (2026-10-20): Renut's Direct3D-level renderer (src/renut_engine/gpu, from reNut by masterspike52 through
// banjo-nx), chosen at boot with sa2_renderer = "renut" (docs/renut-renderer.md).
#if SA2_RENUT_RENDERER
#include "renut_engine/gpu/banjo_renut_select.h"
#include "renut_engine/gpu/overlay/app_integration.h"
#include "renut_engine/gpu/banjo_renut_capture.h"
#endif

REXCVAR_DEFINE_STRING(wwe2k14_gpu_backend, "vulkan", "WWE2K14",
                      "Backend of the emulated GPU on the PC: vulkan, d3d12 or any");

class Sa2App : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<Sa2App>(new Sa2App(ctx, "sa2", PPCImageConfig));
  }

  // The Switch build's fixed settings (app/sa2_switch_defaults.toml, compiled in): applied before sa2.toml, which
  // holds only the player's options (and may still override any of these).
  std::string_view BuiltInConfig() const override {
#if defined(SA2_BUILTIN_CONFIG)
    return kSa2BuiltInConfig;
#else
    return {};
#endif
  }
  // Without an sa2.toml next to the NRO, the player's default one is written there (app/sa2_switch.toml).
  std::string_view DefaultConfigFile() const override {
#if defined(SA2_BUILTIN_CONFIG)
    return kSa2PlayerConfig;
#else
    return {};
#endif
  }

  void OnPostInitLogging() override {
    // The runtime defaults to no GPU plugin: select ReXGlue's Xenos implementation, keeping an explicit
    // command-line or config-file choice.
    if (!rex::cvar::HasNonDefaultValue("gpu_plugin")) {
      rex::cvar::SetFlagByName("gpu_plugin", "xenos");
    }
    // Which enhancements run (own key + group master), in one line; before any guest thread exists.
    sa2::enh::Resolve();
    // The game's language (sa2.toml "language"; auto = the system language): before the game asks for it.
    sa2::language::Apply();
  }

  // Without --game_data_root, use a game_root/ folder next to the executable (on the Switch:
  // sdmc:/switch/sa2-nx/game_root), and on a PC build tree the repository's assets/game_root.
  // An explicit path always wins.
  void OnConfigurePaths(rex::PathConfig& paths) override {
#if defined(__SWITCH__)
    // wwe2k14 (2026-12-02): the player's settings are wwe2k14.toml next to the NRO. A 1.0.0 install has sa2.toml there:
    // it is renamed once, so the player's changes carry over. The save folder keeps its name (user_data_root).
    if (!paths.config_path.empty()) {
      const auto config = paths.config_path.parent_path() / "wwe2k14.toml";
      const auto old_config = paths.config_path.parent_path() / "sa2.toml";
      std::error_code rename_ec;
      if (!std::filesystem::exists(config, rename_ec) && std::filesystem::exists(old_config, rename_ec))
        std::filesystem::rename(old_config, config, rename_ec);
      paths.config_path = config;
    }
#endif
    if (!paths.game_data_root.empty()) {
      return;
    }
    std::error_code ec;
    const auto folder = rex::filesystem::GetExecutableFolder();
    if (folder.empty()) {
      return;
    }
    for (auto candidate = folder; !candidate.empty(); candidate = candidate.parent_path()) {
      for (const auto& sub : {std::filesystem::path("game_root"),
                              std::filesystem::path("assets") / "game_root"}) {
        // The folder itself, or only its asset cache (game_root.nxpack + .nxidx, see sdk pack_device.h).
        auto pack = candidate / sub;
        pack += ".nxpack";
        if (std::filesystem::is_regular_file(candidate / sub / "default.xex", ec) ||
            std::filesystem::is_regular_file(pack, ec)) {
          paths.game_data_root = candidate / sub;
          return;
        }
      }
      if (candidate == candidate.parent_path()) {
        break;
      }
    }
  }

  // Stage 2: with sa2_renderer_native = true the graphics system is the app's own native Vulkan renderer
  // (src/me), and the emulated Xenos GPU plugin is not loaded (ReXApp only loads it when config.graphics is empty).
  void OnPreSetup(rex::RuntimeConfig& config) override {
    fotlabs::intro::Play();
    sa2::enh::ApplyGpuBoost();
    if (!rex::cvar::HasNonDefaultValue("ignore_offset_for_ranged_allocations"))
      rex::cvar::SetFlagByName("ignore_offset_for_ranged_allocations", "true");
#if !defined(__SWITCH__)
    // Renut on the PC: Vulkan as well, so both renderers run on the same API (its own default is D3D12).
    if (!rex::cvar::HasNonDefaultValue("renut_gpu_backend")) rex::cvar::SetFlagByName("renut_gpu_backend", "vulkan");
#endif
#if SA2_RENUT_RENDERER
    if (banjo::renut_gpu::Active()) {
      // No SDK graphics system and no GPU plugin: the renderer is the app's (its own window swapchain and thread).
      renut::gpu::ConfigureRuntime(config);
      REXLOG_INFO("graphics: Renut's Direct3D-level renderer (sa2_renderer = renut: no PM4 ring, no EDRAM)");
      return;
    }
#endif
    if (me::native::Enabled()) {
      config.graphics = me::native::CreateGraphicsSystem();
      REXLOG_INFO("graphics: native Vulkan renderer (PM4 ring)");
    }
    ApplyGameSettings(config);
  }

  // WWE 2K14's settings, found by Jarrodfeng's PC port (src/wwe2k14_app.h, BSD-3). Each only if left at its default.
  void ApplyGameSettings(rex::RuntimeConfig& config) {
    const auto set_default = [](const char* name, const char* value) {
      if (!rex::cvar::HasNonDefaultValue(name)) rex::cvar::SetFlagByName(name, value);
    };
#if !defined(__SWITCH__)
    // The emulated GPU, for the PC reference picture. D3D12 hung the device 70 s into the first boot, and the PC port
    // notes the same title faulting there: Vulkan. Its plugin registers its settings when it loads, so load it here.
    if (config.graphics || config.gpu_plugin.empty()) return;
    config.graphics = rex::system::LoadGpuPlugin(config.gpu_plugin, REXCVAR_GET(wwe2k14_gpu_backend));
    // The game sets the "invalid" type on many texture fetch constants; skipping those darkens the arena.
    set_default("gpu_allow_invalid_fetch_constants", "true");
    // The default render target path loses depth and flashes black in this game.
    set_default("render_target_path_vulkan", "fsi");
#else
    (void)config;
#endif
  }

#if SA2_RENUT_RENDERER
  // Renut's renderer draws the SDK's menus through its own plume drawer, resizes its swapchain itself, and starts once
  // the window exists (here, before the game: the paths are final).
  std::unique_ptr<rex::ui::ImmediateDrawer> OnCreateImmediateDrawer() override {
    if (banjo::renut_gpu::Active()) return renut::gpu::CreateOverlayDrawer();
    return rex::ReXApp::OnCreateImmediateDrawer();
  }
  void OnWindowPixelSizeChanged(uint32_t pixel_width, uint32_t pixel_height) override {
    rex::ReXApp::OnWindowPixelSizeChanged(pixel_width, pixel_height);
    if (banjo::renut_gpu::Active()) renut::gpu::OnWindowResized();
  }
  std::optional<rex::PathConfig> OnFinalizePaths(const rex::PathConfig& defaults,
                                                 std::function<void(rex::PathConfig)> resume) override {
    if (banjo::renut_gpu::Active()) renut::gpu::StartRenderer(app_context(), [this] { return imgui_drawer(); });
    return rex::ReXApp::OnFinalizePaths(defaults, std::move(resume));
  }
#endif

  // Video recording of the game image for testing (sa2_video_s = N seconds after start; 0 = off). Taken from the
  // presenter's guest output, so it works minimized and nothing can cover it.
  void OnPostSetup() override {
    wwe2k14::small_alloc::Enable();
    wwe2k14::debug::StartWatch(app_context(), window());
    // PC only: the sampling CPU profiler (sa2_cpu_profile_from_s) and the stack dump (sa2_stack_dump_s).
    nfsmw::perfil_pc::Arrancar();
    // Every 10 s: how often each active enhancement was used (a log shows they really ran).
    sa2::enh::StartReport();
    // DLC packages from dlc/ next to the executable go into the content store before the game starts looking.
    sa2::dlc::InstallPackages(runtime());
    // PC: the key that simulates docking / undocking (render resolution, bind_sa2_docked = F9).
    sa2::render::RegisterKeys();
#if SA2_RENUT_RENDERER
    if (banjo::renut_gpu::Active())
      sa2::capture::StartWithSource([](rex::ui::RawImage& image) { return renut::gpu::CaptureFrame(image); });
    else
#endif
    sa2::capture::Start([this]() -> rex::ui::Presenter* {
      const auto* rt = runtime();
      const auto* graphics = rt ? rt->graphics_system() : nullptr;
      return graphics ? graphics->presenter() : nullptr;
    });
    // The PGO-instrumented build (SA2_PGO=generate) saves its counts to pgo/ every 2 minutes (nothing otherwise).
    sa2::pgo::Start();
  }

  // The PGO-instrumented build saves its counts when the game loses focus (HOME menu): it may be closed from there.
  void OnWindowFocusChanged(bool focused) override {
    if (!focused) sa2::pgo::DumpNow();
  }

  void OnShutdown() override {
#if SA2_RENUT_RENDERER
    if (banjo::renut_gpu::Active()) renut::gpu::ShutdownRenderer();
#endif
    nfsmw::perfil_pc::Parar();
    sa2::capture::Stop();
    sa2::pgo::Stop();
  }

  // Analysis aid: with SA2_DUMP_IMAGE=<file>, write the loaded guest image (image_base..image_base+image_size) so
  // code pointers stored in data can be scanned for (tools/pointer_scan.py). Does nothing unless the variable is set.
  void OnPostLoadXexImage() override {
    if (!runtime() || !runtime()->memory()) {
      return;
    }
    const char* path = std::getenv("SA2_DUMP_IMAGE");
    if (!path) {
      return;
    }
    const uint8_t* image =
        runtime()->memory()->TranslateVirtual<const uint8_t*>(PPCImageConfig.image_base);
    if (std::FILE* f = std::fopen(path, "wb")) {
      std::fwrite(image, 1, PPCImageConfig.image_size, f);
      std::fclose(f);
      REXLOG_INFO("guest image written to {}", path);
    }
  }
};
