# What UFC 3's port has that this base does not

Written 2026-11-05 from UFC 3's `claude/equivalence-audit-951977` trunk (`native/`) and this repo's source. "Base" was
kameo-nx at `f050e16e` when written; sa2-nx, now the base, has a similar set and has not been searched separately. "In base" comes from searching this tree, so a "no" means no such code by name, not proof
that nothing similar exists.

UFC 3 runs on its own runtime on SDK 0.8. None of this can be copied in unchanged: each item is a port to this base's
SDK 0.10 and Renut renderer. Replay figures are heavy-window bench numbers, not live speed.

## Worth taking, most likely return first

| Item | UFC 3 source | In base | Evidence in UFC 3 | Moving it to WWE |
|---|---|---|---|---|
| Thread-cache malloc | `native/src/switch_tcache_malloc.cpp` | no | Bout CP and render threads spent ~70 % in the newlib malloc lock | generic; profile WWE first, the base's Renut path allocates less |
| Materials, delta binds, renderer as sole owner | `native/src/native_draw.cpp`, `packed_consumer.cpp` | partly: Renut has its own record path | direct path 20.2 -> 18.5 ms on replay | ideas only; the packed consumer does not transfer, see below |
| XDK draw entry at D3D level | `native/region/xdk_draw.h`, `native_d3d.cpp` | hooks, not this code | native `DrawIndexedVertices` at twin `82CB19E0` | twins exist; device offset differs by 128 (`dev+15204` -> `dev+15332`) |
| Guest-write stamps and persistent resources | `native/include/ufc3/native/guest_write_stamps.h`, `resource_registry.cpp` | store cards do the same job | fewer hashes and copies | compare with store cards before moving anything |
| Graphics constant copy | `native/src/graphics_constant_copy.cpp` | not checked | part of the constant split, ~0.5 CPU-ms | XDK level, needs the offset table |
| Cloth quality | `native/src/cloth_quality.cpp` | no | twin `82693AF8` -> `82F77120` | twin exists, check what WWE's cloth asks for; other ports report a cloth handshake race |
| Physics and audio roots at native cost | `native_hot_regions.cpp` | hot copies do this generically | census | use the base's hot copies from a console profile; UFC's regions have no twin |
| Native animation kernel | UFC `82235F58` | no | bit-exact, moved the anim thread | **no twin in WWE**; find WWE's own from a profile first |
| XMA decoder and pacer backlog limit | `native/src/xma_decoder.cpp`, `guest_audio_sink.cpp` | SDK's decoder, XAudio mixer on core 3 | sleep recovery clean | WWE's audio load decides; compare on a console profile |
| Core placement findings | `docs/FOUR_CORE_2026-11-01.md` | four-core forwarder | renderer on core 3 costs ~5.8 ms live | a measurement to repeat, not code |

## Tooling and method

| Item | UFC 3 source | In base | Note |
|---|---|---|---|
| Bench host and in-boot sweeps | `native/src/switch_bench.cpp` | run scripts, no sweep | saves console runs, which are expensive and need the user's go-ahead |
| Replay capsule of a real bout | `capsule_main.cpp`, `captured_frame_renderer.cpp` | no | judges the renderer on identical frames; needs a WWE capture |
| Whole-frame picture check and flash watch | `crowd.py` and its successors | contact sheets | `crowd.py` missed timer and text regressions on UFC; use the whole-frame check |
| Early marker, boot timeline, stderr redirect | `early_marker.cpp`, `boot_timeline.cpp`, `stderr_redirect.cpp` | has logs | useful if the console boot hangs before logging starts |

## Player-facing

| Item | UFC 3 source | In base | Note |
|---|---|---|---|
| Shaped HD rumble | `native/src/switch_rumble.cpp` (94741a7) | has rumble, simpler | not yet felt on UFC's console |
| Save packages | `content_storage.cpp` | SDK content devices | ran on the console for UFC; Gamer Profile warning cause unknown |

## Does not apply

- UFC's FFmpeg Bink path (`bink_*.cpp`): WWE plays Bink 2 in guest `RADCODE`.
- UFC's game formats, text and render lists.
- `RemapOwnImage`: same idea as the base's `switch_code_blocks.cpp`, one is enough.

## The other direction

The base already has what UFC 3 lacks: store cards, post-codegen passes, hot copies, `.nxpack` and a browser installer.
Taking those back into UFC 3 is a separate decision for the user.
