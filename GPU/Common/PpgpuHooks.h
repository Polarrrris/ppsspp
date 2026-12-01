// lcs-ppgpu: hooks the LCS bridge uses to adjust the game's 2D (through-mode)
// draws, e.g. to keep HUD shapes right when the 16:9 frame is shown at 4:3.
#pragma once

#include <functional>
#include <mutex>
#include <vector>

struct TransformedVertex;

// Called by RunSoftwareTransform for every through-mode batch, after the
// vertices are read and before rectangles are expanded. prim is GEPrimitiveType.
extern void (*g_ppgpuThroughHook)(TransformedVertex *verts, int count, int prim);
// While a through hook is set, each through-mode PRIM is flushed on its own,
// so the hook sees one element at a time.
// Count of non-through (3D) PRIMs submitted while a through hook is set;
// the bridge resets it each frame.
extern int g_ppgpuNonThroughPrims;
// Render target (raw frame buffer address) of the latest non-through draw.
extern u32 g_ppgpuLast3DTarget;
// Speed trade-offs (pphle), both off by default:
// false: skip the per-draw CPU frustum test (scans every vertex of each 3D draw);
// every draw goes to the GPU, which clips it itself.
extern bool g_ppgpuCpuCull;
// > 0: a texture already hashed within this many frames isn't hashed again
// (changes to it show up to that many frames late).
extern int g_ppgpuTexRehashFrames;
// Statistics: 3D draws tested by the CPU frustum test / culled by it, texture hashes.
extern unsigned g_ppgpuCullTested, g_ppgpuCullCulled, g_ppgpuTexHashes;
// Scissor Y remap for the current draw: y' = anchor + (y - anchor) * scale.
extern bool g_ppgpuScissorActive;
extern float g_ppgpuScissorAnchor;
extern float g_ppgpuScissorScale;

// GE on a worker thread (pphle). When set, GPUCommon::ProcessDLQueue first asks
// the hook; true means the embedder took the work and runs ProcessDLQueue
// itself later on another thread (where the hook returns false).
extern bool (*g_ppgpuDLQueueHook)();
// Set on that thread: the GE's kernel side effects (__GeTriggerSync,
// __GeTriggerInterrupt) are queued here instead of run, and the embedder
// runs them on the emulator thread once the worker is idle.
extern thread_local bool g_ppgpuGeDeferHle;
extern std::vector<std::function<void()>> g_ppgpuGeDeferred;

// With the GE on a worker: the lock over display-list queue/state. Whoever runs
// GPUCommon::ProcessDLQueue holds it, and ProcessDLQueue releases it while it
// executes a list's commands (when g_ppgpuGeLockActive), so the emulator thread
// can enqueue the next list or deliver a GE interrupt meanwhile.
extern std::mutex g_ppgpuGeLock;
extern bool g_ppgpuGeLockActive;
// Guards g_ppgpuGeDeferred (the worker appends, the emulator thread drains).
extern std::mutex g_ppgpuGeDeferredMutex;

// Frame output on the GE worker (pphle). GPU work outside display lists (sceDisplay's
// flip: setting the shown frame buffer, the per-frame GPU bookkeeping) goes through
// ppgpuRunGpu: with the hook set it becomes a job the worker runs in order with the
// lists; without it, it runs at once as before.
extern void (*g_ppgpuGpuJobHook)(std::function<void()> job);
inline void ppgpuRunGpu(std::function<void()> job) {
	if (g_ppgpuGpuJobHook)
		g_ppgpuGpuJobHook(std::move(job));
	else
		job();
}
// "Was anything drawn since the last flip?" answered by the embedder (the GPU may be
// busy on the worker); really = the final check of a flip, which also resets it.
extern bool (*g_ppgpuFramebufferDirtyHook)(bool really);
// A list was enqueued (EnqueueList), and: may this not-yet-started list start now?
// (false keeps it queued, so it doesn't overtake a GPU job posted before it).
extern void (*g_ppgpuOnEnqueueHook)(int listId);
extern bool (*g_ppgpuBeforeListStartHook)(int listId);
