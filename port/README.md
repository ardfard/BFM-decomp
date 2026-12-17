# Brave Fencer Musashi — Native PC Port (120+ FPS)

A native Linux x86_64 PC port of *Brave Fencer Musashi* (SLUS-00726) built via MIPS R3000A → C static recompilation, PsyQ HLE (OpenGL 3.3 + SDL2 + 24-voice ADPCM SPU), and a **decoupled 30Hz simulation + arbitrary-FPS (120/144/240+ FPS) interpolation engine**.

## Run

From the repository root (where `extracted/retail/` lives):

```bash
./port/build/bfm_pc --fps 120 --scale 4
```

### CLI Options
- `--fps <N>` — Target render FPS with interpolation (default: `120`; supports `60`, `120`, `144`, `240`, etc.; `30` disables interpolation)
- `--scale <1..8>` — Internal rendering resolution scale (default: `4` → 1280×960)
- `--data <dir>` — Path to `extracted/retail` (default: `extracted/retail`)
- `--saves <dir>` — Save directory (default: `port/saves`)
- `--plugins <dir>` — Optional directory of compiled `ov_*.so` overlay plugins
- `--headless` / `--frames <N>` / `--screenshot <out.ppm>` — Offscreen testing & screenshot capture

### Controls
- **Move**: `WASD` or Arrow Keys (or Gamepad Left Stick / D-Pad)
- **Jump / Confirm (Cross)**: `Z` or `J` (Gamepad `A`)
- **Fusion / Attack (Square)**: `X` or `K` (Gamepad `X`)
- **Lumina / Cancel (Circle)**: `C` or `L` (Gamepad `B`)
- **Assimilate / Menu (Triangle)**: `V` or `I` (Gamepad `Y`)
- **Start**: `Enter` or `Space` · **Select**: `Tab` or `Backspace`
- **L1 / R1**: `Q` / `E` · **L2 / R2**: `1` / `3`

### Live Hotkeys
- **`F1`**: Cycle target FPS (`30 → 60 → 120 → 144 → 240`)
- **`F2`**: Toggle interpolation ON/OFF
- **`F12`**: Save screenshot (`port/screenshot_XXXX.ppm`)
- **`Esc`**: Quit

## Rebuild

```bash
# Recompile core binaries (EXE + resident + boot/title + tut_forest)
python3 port/tools/recomp.py SLUS_007.26 resident md_MAIN_001 md_MAIN_003 md_MAIN_007 md_MAIN_008 md_MAIN_011 ov_SC01_077

# Build native executable
cmake -S port -B port/build -G Ninja
ninja -C port/build -j$(nproc)
```

All other location overlays (`ov_*`, `md_*`) work seamlessly via the built-in MIPS R3000A fallback engine in `port/src/cpu.cpp`, or can be pre-compiled natively with `python3 port/tools/recomp.py --all --plugins`.

## Architecture
- `port/tools/recomp.py` — MIPS R3000A + GTE (COP2) → C static recompiler
- `port/src/cpu.h`, `port/src/cpu.cpp` — 2MB PS1 RAM + 1KB scratchpad, overlay fingerprint binder, and R3000A fallback executor
- `port/src/gte.h`, `port/src/gte.cpp` — Bit-exact software PS1 GTE coprocessor (all 22 commands + UNR division)
- `port/src/gpu_gl.h`, `port/src/gpu_gl.cpp` — OpenGL 3.3 PS1 GPU + 1024×512 `GL_R16UI` VRAM (4bpp/8bpp CLUT, 15bpp direct, semi-transparency modes 0–3, Gouraud shading, upscaled FBO)
- `port/src/spu.h`, `port/src/spu.cpp` — 24-voice PS1 ADPCM synthesizer via SDL2 audio
- `port/src/psyq_hle.h`, `port/src/psyq_hle.cpp` — PsyQ HLE (`libetc`, `libgpu`, `libcd` virtual Mode2/Form1 reader over `extracted/retail/`, `libpad` SDL2 keyboard/controller, `libspu`, `libmcrd`, BIOS)
- `port/src/interp.h`, `port/src/interp.cpp` — 120+ FPS decoupled 30Hz simulation + fractional interpolation (camera with cut detection, 192 3D models + unpacked/packed 12-bit skeletal bone poses, 256 sprites, direct-OT skybox/UI/VFX replay, and independent 60Hz `VSyncCallback` audio pacing)
