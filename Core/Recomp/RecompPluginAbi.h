// Recompiled-game plugin ABI (C, no PPSSPP types).
//
// A plugin is a shared library holding one statically recompiled PSP game (the
// generated code plus its runtime). PPSSPP loads it when a game whose DISC_ID the
// plugin lists is started with "Recompiled" mode on, and runs the plugin's code
// where its own JIT/interpreter would run the CPU. Everything else (kernel, HLE,
// GPU, audio, input, UI, save states of the rest) stays PPSSPP.
//
// The plugin exports C symbols (see RecompPluginExports); the host passes it a
// RecompHostApi. Version 1.
#ifndef RECOMP_PLUGIN_ABI_H
#define RECOMP_PLUGIN_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RECOMP_ABI_VERSION 1

// The register file in a layout of its own, so neither side needs the other's headers.
// Same shapes as PPSSPP's MIPSState: vfpu is m*16 + y*4 + x, fcr31 holds the FP condition in bit 23.
typedef struct RecompRegs {
	uint32_t gpr[32];
	uint32_t fpr[32];   // float bits
	uint32_t vfpu[128]; // float bits
	uint32_t vfpu_ctrl[16];
	uint32_t hi, lo, pc, fcr31;
} RecompRegs;

// Returned by host calls that may have advanced emulation (syscall, interpret).
enum {
	// CoreTiming wants to run, or PPSSPP's core state left "running the CPU" (a display list
	// to run, a frame to show, a stop). The plugin must hand control back: store its registers
	// with set_regs, then unwind to its run function's return.
	RECOMP_FLAG_YIELD = 1,
	// pc is not where the plugin expected (thread switch, interrupt, callback): reload the
	// registers with get_regs and unwind nested native frames.
	RECOMP_FLAG_CONTEXT_CHANGED = 2,
	// The core stopped (error, exit, power down).
	RECOMP_FLAG_STOPPED = 4,
};

// Does the plugin have recompiled code for this guest PC? (interpret() runs PPSSPP's interpreter
// until it reaches one.)
typedef int (*RecompHasCodeFn)(void *user, uint32_t pc);

// Vertical remap for one 2D draw: y' = anchor_y + (y - anchor_y) * scale_y. See RecompThroughDraw.
typedef struct RecompDrawRemap {
	int apply;
	float anchor_y;
	float scale_y;
	int snap_y;  // round the remapped y to whole pixels
} RecompDrawRemap;

// One 2D ("through mode") draw as the GPU is about to submit it. Runs on the GE thread.
typedef struct RecompThroughDraw {
	int prim;                 // GE primitive (3 triangles, 6 rectangles ...)
	int vertex_count;
	float min_x, min_y, max_x, max_y;
	float frame_width, frame_height;
	int to_frame;             // targets the buffer the frame's latest 3D draw went to
	int clear;
	int depth_test, depth_write;
	int texture_is_framebuffer;
	int textured;
	int draws_3d_this_frame;  // non-through draws so far in this frame
} RecompThroughDraw;
typedef RecompDrawRemap (*RecompThroughDrawHook)(const RecompThroughDraw *draw);

// Decides for a display list that is about to start (its start address) whether the GE must run it
// synchronously (nonzero) instead of on the worker thread.
typedef int32_t (*RecompGeListPolicy)(uint32_t list_start);

typedef struct RecompHostApi {
	uint32_t abi_version;
	uint32_t struct_size;

	// Guest memory, as PPSSPP maps it: RAM from 0x08000000, VRAM from 0x04000000.
	uint8_t *ram;
	uint8_t *vram;
	uint32_t ram_size;

	// Registers: PPSSPP's current CPU state <-> the plugin's.
	void (*get_regs)(RecompRegs *regs);
	void (*set_regs)(const RecompRegs *regs);

	// Runs PPSSPP's handler for the syscall instruction `op` (an import stub's second word) with
	// the registers last given to set_regs; execution continues at resume_pc. Registers are the
	// plugin's again afterwards via get_regs. Returns RECOMP_FLAG_*.
	uint32_t (*syscall)(uint32_t op, uint32_t resume_pc);

	// PPSSPP's interpreter from the registers last given to set_regs, until has_code(pc) is true
	// (and not in a delay slot), a flag is raised or max_steps ran. Returns RECOMP_FLAG_*.
	uint32_t (*interpret)(RecompHasCodeFn has_code, void *user, uint32_t max_steps);

	// Charges guest cycles to CoreTiming (recompiled code has no instruction count to go by).
	// Returns RECOMP_FLAG_YIELD when time is due.
	uint32_t (*charge_cycles)(int32_t cycles);

	int32_t (*current_thread)(void);
	const char *(*thread_name)(int32_t uid);
	const char *(*hle_name)(const char *library, uint32_t nid);  // may be ""

	// Diagnostics. level: 0 error, 1 warning, 2 info, 3 debug.
	void (*log)(int level, const char *message);
	// Ask PPSSPP to stop the game with a message (the plugin cannot continue).
	void (*stop)(const char *message);

	// The user's settings for this game (see RecompPluginInfo::settings_json); the default given
	// is returned for a key that is unset.
	int32_t (*get_int)(const char *key, int32_t def);
	float (*get_float)(const char *key, float def);
	int32_t (*get_bool)(const char *key, int32_t def);

	// Present GE-drawn frames at this width/height (0 = the frame's own shape). CPU-drawn frames
	// (movies) keep theirs.
	void (*set_display_aspect)(float aspect);
	// Hook the game's 2D draws (HUD remap and such); NULL removes it.
	void (*set_through_draw_hook)(RecompThroughDrawHook hook);

	// Added after the first release: check struct_size covers it before calling.
	// Run PPSSPP's GE (display lists) on a worker thread alongside the game code. The policy may be
	// NULL (every list runs on the worker). Returns nonzero if it is on. Call it from init; a game
	// that rewrites a list right after enqueueing it must provide the policy.
	int32_t (*set_ge_async)(RecompGeListPolicy policy);
} RecompHostApi;

typedef struct RecompPluginInfo {
	uint32_t abi_version;     // RECOMP_ABI_VERSION the plugin was built for
	const char *name;         // shown in the UI, e.g. "GTA: Liberty City Stories"
	const char *const *game_ids;  // NULL-terminated DISC_IDs, e.g. "ULUS10041"
	// Needs the PSP-2000's extra RAM mapped above the user partition (see CoreParameter::mapExtraRam).
	int map_extra_ram;
	// Cycles charged per dispatch of recompiled code; 0 = host default.
	int cycles_per_dispatch;
	// The game's settings, as JSON (see docs/recomp-plugins.md):
	//   {"settings":[{"key":"aspect","type":"choice","label":"Aspect ratio","default":0,
	//                 "choices":["Original","4:3"],"hint":"..."}, {"type":"bool"|"int"|"float", ...}]}
	// "header" items (just "label") start a group.
	const char *settings_json;
} RecompPluginInfo;

// Exported symbols of a plugin (all C linkage):
//
//   const RecompPluginInfo *recomp_plugin_info(void);
//       Cheap, callable before anything is booted (the UI lists the plugin and its settings).
//
//   int recomp_plugin_init(const RecompHostApi *host);
//       The game is loaded in PPSSPP's memory, not yet running. Non-zero = failure
//       (the host falls back to PPSSPP's own CPU).
//
//   void recomp_plugin_run(void);
//       Run guest code from PPSSPP's current registers (host->get_regs) until the host asks
//       for control back (a host call returned RECOMP_FLAG_YIELD / _STOPPED). Registers must be
//       stored with host->set_regs before returning. Called again to resume.
//
//   void recomp_plugin_settings_changed(void);
//       The user changed this game's settings while it runs; re-read what matters.
//
//   void recomp_plugin_shutdown(void);
typedef const RecompPluginInfo *(*RecompPluginInfoFn)(void);
typedef int (*RecompPluginInitFn)(const RecompHostApi *host);
typedef void (*RecompPluginRunFn)(void);
typedef void (*RecompPluginSettingsChangedFn)(void);
typedef void (*RecompPluginShutdownFn)(void);

#ifdef __cplusplus
}
#endif

#endif
