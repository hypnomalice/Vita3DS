# Vita3DS

Clean-room MIT **Nintendo 3DS-on-PS Vita** static recompilation SDK, ARM11 (ARMv6K + VFPv2) recompiler, and CTR OS HLE runtime powered by [`VitaPICA`](https://github.com/hypnomalice/VitaPICA) and [`VitaGXM`](https://github.com/hypnomalice/VitaGXM).

Part of **VitaSuite** (`vita-suite`).

## Architecture

| Component | Description |
|---|---|
| `tools/v3ds_recomp.py` | Static ARMv6K + VFPv2 → C++ recompiler supporting decrypted `.cci`/`.cxi` (NCSD/NCCH + BLZ `.code`), `.3dsx` homebrew binaries, and `--raw-arm` images. Discovers functions, ARMCC switch tables, and emits chunked C++ translation units + an O(1) indirect dispatch table. |
| `src/v3ds_mem.c` | Branchless 4 KiB page-table 3DS virtual memory (`0x00000000..0x1FFFFFFF`) with zero-endian-swap inline load/store + `LDREX`/`STREX` atomics and configurable heap/linear FCRAM pools. |
| `src/v3ds_loader.c` | Clean-room `.3dsx` homebrew loader (segment mapping + absolute/relative relocation tables) and NCCH/NCSD ExeFS BLZ `.code` extractor. |
| `src/v3ds_kernel.c` | CTR Horizon OS kernel SVC HLE (`ControlMemory`, `CreateThread`, `CreateEvent`/`Mutex`/`Semaphore`, `WaitSynchronization1/N`, `ArbitrateAddress`, `MapMemoryBlock`, `ConnectToPort`, `SendSyncRequest`, `GetSystemTick`). |
| `src/v3ds_services.c` | IPC HLE for `srv:`, `gsp::Gpu` (GSP shared-memory command queue → `VitaPICA`), `hid:USER` (shared-memory ring buffers + Circle Pad / front touch), `apt:U`, `cfg:u`, `ptm:u`, `ndm:u`. |
| `src/v3ds_fs.c` | RomFS IVFC + `.cci` reader plus persistent `save:` / `extdata:` backing on `ux0:data/`. |
| `src/v3ds_dsp.c` | 24-voice Nintendo 3DS DSP HLE + GC/3DS ADPCM decoder feeding Vita `SceAudio` on a dedicated core. |
| `src/v3ds_y2r.c` | Hardware-equivalent Y2R YUV420/422 → RGB565/RGBA8 video color-space converter. |

## Build & Install

### Host Unit Tests + End-to-End ARM11 Recompilation Verification (ASan + UBSan)
```bash
cmake -S . -B build-host -DVITA3DS_HOST_ONLY=ON -DVITA3DS_VITAPICA_DIR=/path/to/VitaPICA \
  -DCMAKE_C_FLAGS="-O1 -g -fsanitize=address,undefined" \
  -DCMAKE_CXX_FLAGS="-O1 -g -fsanitize=address,undefined" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-host -j
ctest --test-dir build-host --output-on-failure
```

### PS Vita (VitaSDK)
```bash
cmake -S . -B build-vita -DCMAKE_BUILD_TYPE=Release
cmake --build build-vita -j
cmake --install build-vita --prefix "$VITASDK/arm-vita-eabi"
```

### Live Hardware Showcase (`examples/01_dualscreen_3d`)
Demonstrates a real ARMv6K 3DS `.3dsx` guest program statically lifted by `tools/v3ds_recomp.py` running on Core 1, calling real 3DS SVCs (`ControlMemory`, `ConnectToPort`, `SendSyncRequest` → `gsp::Gpu` + `hid:USER`), submitting real PICA200 command lists + DVLB `.shbin` vertex shader + 6-stage TEV + Morton-tiled ETC1 texture (hardware-transcoded to DXT1 in CDRAM) for both Top (960×544 HD) and Bottom (640×480 2× HD) screens at 60 FPS with live 5-mode dual-screen layout switching and front-touchscreen interaction.

## License

MIT — see [LICENSE](LICENSE).
