#include "cpu.h"
#include "gpu_gl.h"
#include "psyq_hle.h"
#include "interp.h"
#include "mod_registry.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

static bool load_psx_exe(CpuCtx *ctx, const std::string &path, u32 &out_pc0, u32 &out_sp) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        fprintf(stderr, "[BOOT] Cannot open PS-X EXE: %s\n", path.c_str());
        return false;
    }
    u8 hdr[0x800];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fclose(f);
        return false;
    }
    if (memcmp(hdr, "PS-X EXE", 8) != 0) {
        fprintf(stderr, "[BOOT] Invalid PS-X EXE magic in %s\n", path.c_str());
        fclose(f);
        return false;
    }
    u32 pc0, gp0, t_addr, t_size, sp_base, sp_off;
    memcpy(&pc0,     hdr + 0x10, 4);
    memcpy(&gp0,     hdr + 0x14, 4);
    memcpy(&t_addr,  hdr + 0x18, 4);
    memcpy(&t_size,  hdr + 0x1C, 4);
    memcpy(&sp_base, hdr + 0x30, 4);
    memcpy(&sp_off,  hdr + 0x34, 4);

    u32 phys = t_addr & 0x1FFFFFFFu;
    if (phys + t_size > PSX_RAM_SIZE) {
        fprintf(stderr, "[BOOT] EXE overflows 2MB PSX RAM\n");
        fclose(f);
        return false;
    }
    size_t got = fread(ctx->ram + phys, 1, t_size, f);
    fclose(f);
    fprintf(stderr, "[BOOT] Loaded %s: pc0=0x%08X t_addr=0x%08X size=0x%X (read 0x%zX)\n",
            path.c_str(), pc0, t_addr, t_size, got);

    out_pc0 = pc0;
    out_sp = (sp_base ? (sp_base + sp_off) : 0x801FFFF0u);
    ctx->r[28] = gp0;
    return true;
}

int main(int argc, char **argv) {
    int target_fps = 120;
    int scale = 4;
    int headless = 0;
    int max_frames = 0;
    std::string data_dir = "extracted/retail";
    std::string save_dir = "port/saves";
    std::string plugin_dir = "";
    std::string screenshot_path = "";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            target_fps = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            scale = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--data") == 0 && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (strcmp(argv[i], "--saves") == 0 && i + 1 < argc) {
            save_dir = argv[++i];
        } else if (strcmp(argv[i], "--plugins") == 0 && i + 1 < argc) {
            plugin_dir = argv[++i];
        } else if (strcmp(argv[i], "--headless") == 0) {
            headless = 1;
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            max_frames = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) {
            screenshot_path = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("Brave Fencer Musashi Native PC Port\n"
                   "Usage: %s [options]\n"
                   "  --fps <N>            Target render FPS with interpolation (default: 120)\n"
                   "  --scale <1..8>       Internal resolution multiplier (default: 4 -> 1280x960)\n"
                   "  --data <dir>         Path to extracted/retail directory\n"
                   "  --saves <dir>        Path to save directory\n"
                   "  --plugins <dir>      Optional directory containing compiled ov_*.so plugins\n"
                   "  --headless           Run offscreen (for testing)\n"
                   "  --frames <N>         Auto-exit after N simulation frames\n"
                   "  --screenshot <ppm>   Save PPM screenshot on auto-exit\n",
                   argv[0]);
            return 0;
        }
    }

    fprintf(stderr, "=== Brave Fencer Musashi Native PC Port ===\n");
    fprintf(stderr, "Target FPS: %d (30Hz simulation + fractional interpolation) | Scale: %dx\n",
            target_fps, scale);

    if (gpu_init(scale, target_fps, headless) != 0) {
        return 1;
    }

    CpuCtx ctx;
    cpu_init(&ctx);

    /* Register main EXE and statically linked overlays */
    for (size_t i = 0; i < g_static_module_count; i++) {
        const PsxOverlayDesc *m = g_static_modules[i];
        if (strcmp(m->alias, "SLUS_007.26") == 0) {
            cpu_register_module(m);
            fprintf(stderr, "[BOOT] Registered main EXE module (%u recompiled funcs)\n", m->entry_count);
        } else {
            cpu_register_known_overlay(m);
        }
    }
    if (!plugin_dir.empty()) {
        cpu_set_plugin_dir(plugin_dir.c_str());
    }

    u32 pc0 = 0, sp = 0;
    if (!load_psx_exe(&ctx, data_dir + "/SLUS_007.26", pc0, sp)) {
        gpu_shutdown();
        cpu_shutdown(&ctx);
        return 1;
    }
    ctx.r[29] = sp;
    ctx.r[30] = sp;
    ctx.r[31] = 0x80000000u;

    interp_init(target_fps);
    psyq_hle_init(&ctx, data_dir.c_str(), save_dir.c_str());
    if (max_frames > 0) {
        psyq_set_auto_test(max_frames, screenshot_path.c_str());
    }

    /* Enter recompiled PS1 start() -> main()! */
    cpu_enter(&ctx, pc0);

    psyq_hle_shutdown();
    cpu_shutdown(&ctx);
    gpu_shutdown();
    fprintf(stderr, "[BOOT] Clean exit.\n");
    return 0;
}
