#pragma once

// Runs PPSSPP's GE (display list execution) on a worker thread while the recompiled game code
// runs on the emulator thread, like the real PSP where the GE works alongside the CPU.
//
// The emulator thread waits for the worker ("join") before anything that touches GPU or GE state:
// GE/display/utility calls, cache flushes, interpreted kernel code, CoreTiming events not known to
// be GPU-free, and before leaving the CPU loop (the frame is presented by PPSSPP on this thread).
// The GE's kernel side effects (sync events, GE interrupts) are queued on the worker and run on
// the emulator thread. A game that rewrites a display list right after enqueueing it says which
// lists must run synchronously (RecompGeListPolicy).

#include <cstdint>

#include "Core/Recomp/RecompPluginAbi.h"

namespace Recomp {
namespace Ge {

enum class Access { Free, Lock, Join };

// Starts the worker (once). Returns false if it is already running or disabled by RECOMP_GE_ASYNC=0.
bool Start(RecompGeListPolicy policy);
// Waits for the worker, runs what it left, and stops it.
void Stop();

bool Active();
// True while the worker may be drawing.
bool Busy();

// Waits until the worker is idle, then runs the GE's queued kernel side effects.
void Join();
void ReplayDeferred();

// What a syscall instruction / an interpreted instruction at pc / the CoreTiming events up to
// `until` need while the worker may draw.
Access SyscallAccess(uint32_t op);
Access InterpretAccess(uint32_t pc);
Access EventsAccess(int64_t until);

// Holds the GE queue lock (for the calls that may run while the worker executes a list).
struct LockScope {
	bool taken = false;
	explicit LockScope(bool want);
	~LockScope();
	LockScope(const LockScope &) = delete;
	LockScope &operator=(const LockScope &) = delete;
};

// Called when the CPU loop is left (frame end, pause, exit): the worker is idle afterwards and a
// line of statistics is logged every few seconds.
void LeaveCpuLoop();

}  // namespace Ge
}  // namespace Recomp
