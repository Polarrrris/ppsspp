#include "Core/Recomp/RecompGe.h"

#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

#include "Common/Log.h"
#include "Common/Thread/ThreadUtil.h"
#include "Common/TimeUtil.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HLE/sceDisplay.h"
#include "Core/MIPS/MIPS.h"
#include "GPU/Common/FramebufferManagerCommon.h"
#include "GPU/Common/PpgpuHooks.h"
#include "GPU/GPUCommon.h"
#include "GPU/GPUState.h"
#include "Core/MemMap.h"

namespace Recomp {
namespace Ge {

namespace {

bool g_async = false;
RecompGeListPolicy g_policy = nullptr;
std::thread g_thread;
std::mutex g_mutex;
std::condition_variable g_cv;
std::atomic<bool> g_busy{false};
bool g_request = false, g_quit = false;
double g_wait_s = 0.0;  // emulator-thread time spent waiting at joins
thread_local bool t_worker = false;
thread_local bool t_holds_lock = false;
std::uint64_t g_posted = 0, g_sync_runs = 0;

// GPU jobs outside display lists (sceDisplay's flip bookkeeping), run by the worker in order with
// the lists: a job waits until every list enqueued before it has finished drawing, and lists
// enqueued after it don't start before it ran. seq numbers order lists and jobs.
struct GpuJob {
	std::uint64_t seq;
	std::function<void()> run;
};
std::deque<GpuJob> g_jobs;                    // guarded by g_mutex
std::atomic<std::uint64_t> g_enqueue_seq{0};  // last list's seq
std::uint64_t g_list_seq[64] = {};            // per display list id (emulator thread writes, under the queue lock)

void OnEnqueue(int listId) {
	if (listId >= 0 && listId < 64)
		g_list_seq[listId] = ++g_enqueue_seq;
}

// ProcessDLQueue, before starting a list (queue lock held): not before an earlier job.
bool BeforeListStart(int listId) {
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_jobs.empty() || listId < 0 || listId >= 64 || g_list_seq[listId] <= g_jobs.front().seq;
}

// With the queue lock held: has the GE gone as far as it can with the lists enqueued up to seq?
// Walking the queue in the GE's order, it stops at a list that waits for its finish/signal
// interrupt (delivered by the emulator thread), is paused, or has reached its stall address.
bool ListsDrawnUpTo(std::uint64_t seq) {
	for (int id : gpu->GetDisplayListQueue()) {
		if (id < 0 || id >= 64 || g_list_seq[id] > seq)
			return true;
		const DisplayList &list = gpu->GetDisplayList(id);
		if (list.state == PSP_GE_DL_STATE_COMPLETED)
			continue;
		if (list.pendingInterrupt || list.state == PSP_GE_DL_STATE_PAUSED)
			return true;
		if (list.started && list.pc == list.stall)
			return true;
		return false;  // the GE can still draw it
	}
	return true;
}

// sceDisplay's "drawn since the last flip?": only the worker may touch the framebuffer manager, so
// it consumes those flags after each list and job and publishes them here.
std::atomic<bool> g_dispDirty{false}, g_dispReallyDirty{false};
void WorkerNoteDisplayDirty() {
	if (FramebufferManagerCommon *fbm = gpu->GetFramebufferManagerCommon()) {
		if (fbm->ConsumeDisplayDirty(false))
			g_dispDirty = true;
		if (fbm->ConsumeDisplayDirty(true))
			g_dispReallyDirty = true;
	}
}
// The emulator thread's side; also dirty when the shown buffer changed (movies are drawn by the CPU
// into alternating buffers, no list involved).
std::uint32_t g_fbAtFlip = 0;
bool FramebufferDirty(bool really) {
	PSPPointer<u8> top;
	u32 stride = 0;
	GEBufferFormat fmt{};
	__DisplayGetFramebuf(&top, &stride, &fmt, 0);
	const bool switched = top.ptr != g_fbAtFlip;
	const bool drawn = really ? g_dispReallyDirty.exchange(false) : g_dispDirty.exchange(false);
	if (really)
		g_fbAtFlip = top.ptr;
	return drawn || switched;
}

void PostGpuJob(std::function<void()> job) {
	if (!g_async || t_worker) {
		job();
		return;
	}
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_jobs.push_back({g_enqueue_seq.load(), std::move(job)});
		g_busy = true;
		g_request = true;
	}
	g_cv.notify_all();
}

// Worker: run the jobs whose lists are drawn. Returns true if it ran any (lists held back behind
// them may start now).
bool RunReadyJobs() {
	bool ran = false;
	for (;;) {
		GpuJob job;
		{
			std::lock_guard<std::mutex> ge(g_ppgpuGeLock);
			std::lock_guard<std::mutex> lock(g_mutex);
			if (g_jobs.empty() || !ListsDrawnUpTo(g_jobs.front().seq))
				return ran;
			job = std::move(g_jobs.front());
			g_jobs.pop_front();
		}
		job.run();  // without the queue lock
		WorkerNoteDisplayDirty();
		ran = true;
	}
}

void WorkerMain() {
	SetCurrentThreadName("GEworker");
	t_worker = true;
	g_ppgpuGeDeferHle = true;
	std::unique_lock<std::mutex> lock(g_mutex);
	for (;;) {
		g_cv.wait(lock, [] { return g_request || g_quit; });
		if (g_quit)
			return;
		// Lists enqueued while this ran set the request again: keep going until nothing is left.
		while (g_request) {
			g_request = false;
			lock.unlock();
			{
				std::lock_guard<std::mutex> ge(g_ppgpuGeLock);  // ProcessDLQueue drops it while executing a list
				gpu->ProcessDLQueue();
			}
			WorkerNoteDisplayDirty();
			const bool ran = RunReadyJobs();
			lock.lock();
			if (ran)
				g_request = true;  // lists held back behind a job
		}
		// Idle. Jobs may still be queued, waiting for a list's finish interrupt, which only the
		// emulator thread can deliver: it must not wait on us now.
		g_busy = false;
		g_cv.notify_all();
	}
}

// Called by GPUCommon::ProcessDLQueue on the emulator thread: either with the worker idle (the
// caller joined) or holding the GE queue lock.
bool DLQueueHook() {
	if (t_worker || !g_async)
		return false;
	bool sync = false;
	if (g_policy != nullptr) {
		for (const DisplayList &list : gpu->ActiveDisplayLists()) {
			if (list.pc == list.startpc)
				sync |= g_policy(list.startpc) != 0;  // not started yet: ask once
		}
	}
	if (sync) {
		// Run it here, with the worker idle and the queue lock held exactly once.
		const bool held = t_holds_lock;
		if (held) {
			t_holds_lock = false;
			g_ppgpuGeLock.unlock();
		}
		Join();
		// Earlier GPU jobs come first, or ProcessDLQueue would leave this list queued behind them.
		RunReadyJobs();
		bool jobsPending;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			jobsPending = !g_jobs.empty();
		}
		if (jobsPending) {
			// Still blocked behind an unfinished list: the worker runs it all in order, and the game
			// waits for that as it would for the list run here.
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				g_busy = true;
				g_request = true;
			}
			++g_posted;
			g_cv.notify_all();
			Join();
			++g_sync_runs;
			if (held) {
				g_ppgpuGeLock.lock();
				t_holds_lock = true;
			}
			return true;
		}
		g_ppgpuGeLock.lock();
		++g_sync_runs;
		t_worker = true;  // so this nested call runs the lists here, kernel effects inline
		g_ppgpuGeDeferHle = false;
		gpu->ProcessDLQueue();
		t_worker = false;
		if (held)
			t_holds_lock = true;
		else
			g_ppgpuGeLock.unlock();
		return true;
	}
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_busy = true;
		g_request = true;
	}
	++g_posted;
	g_cv.notify_all();
	return true;
}

bool IsFreeModule(std::string_view library) {
	static const char *const kFree[] = {
		"ThreadManForUser", "IoFileMgrForUser", "sceAudio", "sceSasCore", "sceAtrac3plus", "sceCtrl", "sceRtc",
		"sceUmdUser", "SysMemUserForUser", "LoadExecForUser", "scePower", "sceSuspendForUser", "StdioForUser",
		"UtilsForUser", "InterruptManager", "ModuleMgrForUser", "sceWlanDrv"};
	for (const char *free : kFree) {
		if (library == free)
			return true;
	}
	return false;
}

Access ImportAccess(std::string_view library, std::string_view fn) {
	if (library == "sceGe_user" && fn == "sceGeListEnQueue")
		return Access::Lock;
	// Cache flushes (UtilsForUser) invalidate the texture cache; memcpy/memset may notify the GPU.
	if (fn.find("cache") != std::string_view::npos || fn.find("Cache") != std::string_view::npos ||
		fn.find("Memcpy") != std::string_view::npos || fn.find("Memset") != std::string_view::npos)
		return Access::Join;
	// sceDisplay: waiting for and reading the vblank state is GPU-free; setting the frame buffer is not.
	if (library == "sceDisplay")
		return (fn.find("Wait") == std::string_view::npos && fn.find("Get") == std::string_view::npos) ? Access::Join : Access::Free;
	return IsFreeModule(library) ? Access::Free : Access::Join;
}

bool EventIsGpuFree(const char *name) {
	static const char *const kFree[] = {
		"ScheduledWakeup", "WaitTimeout", "HLEDelayedResult", "AudioUpdate", "AudioUpdateHost", "SasMix",
		"AtracOutput", "IoAsyncNotify", "IoSyncNotify", "CtrlSampleTimer", "BusySyscallDone", "Alarm", "VTimer",
		"UmdTimeout", "UmdChange", "UmdInsertChange", "VBlankWake",
		// sceDisplay's GPU calls are GPU jobs (ppgpuRunGpu) while the worker is on.
		"EnterVBlank", "LeaveVBlank", "AfterFlip"};
	for (const char *f : kFree) {
		if (name != nullptr && std::strcmp(name, f) == 0)
			return true;
	}
	return false;
}

}  // namespace

LockScope::LockScope(bool want) {
	if (want && g_async && !t_holds_lock) {
		g_ppgpuGeLock.lock();
		t_holds_lock = taken = true;
	}
}

LockScope::~LockScope() {
	if (taken) {
		t_holds_lock = false;
		g_ppgpuGeLock.unlock();
	}
}

bool Active() { return g_async; }
bool Busy() { return g_async && g_busy; }

// The GE's kernel side effects, queued on the worker: run them on the emulator thread as soon as
// possible (they only schedule events and queue interrupts), so a list's finish interrupt is
// delivered and the next list can start.
void ReplayDeferred() {
	if (!g_async)
		return;
	std::vector<std::function<void()>> pending;
	{
		std::lock_guard<std::mutex> guard(g_ppgpuGeDeferredMutex);
		if (g_ppgpuGeDeferred.empty())
			return;
		pending.swap(g_ppgpuGeDeferred);
	}
	for (auto &action : pending)
		action();
}

void Join() {
	if (!g_async || t_worker)
		return;
	if (g_busy) {
		const double start = time_now_d();
		std::unique_lock<std::mutex> lock(g_mutex);
		g_cv.wait(lock, [] { return !g_busy; });
		g_wait_s += time_now_d() - start;
	}
	ReplayDeferred();
}

Access SyscallAccess(std::uint32_t op) {
	const int callno = (op >> 6) & 0xFFFFF;
	const int moduleIndex = callno >> 12;
	const int funcIndex = callno & 0xFFF;
	if (moduleIndex < 0 || moduleIndex >= GetNumRegisteredHLEModules())
		return Access::Join;
	const HLEModule *module = GetHLEModuleByIndex(moduleIndex);
	if (!module || funcIndex >= module->numFunctions)
		return Access::Join;
	const char *fn = module->funcTable[funcIndex].name;
	return ImportAccess(module->name, fn ? fn : "");
}

Access EventsAccess(std::int64_t until) {
	static const char *const kGe[] = {"GeInterruptEvent", "GeSyncEvent", "GeCycleEvent"};
	Access need = Access::Free;
	const auto &types = CoreTiming::GetEventTypes();
	for (const CoreTiming::Event *ev = CoreTiming::GetFirstEvent(); ev != nullptr && ev->time <= until; ev = ev->next) {
		const char *name = ev->type >= 0 && ev->type < (int)types.size() ? types[ev->type].name : nullptr;
		if (EventIsGpuFree(name))
			continue;
		bool ge = false;
		for (const char *g : kGe)
			ge |= name != nullptr && std::strcmp(name, g) == 0;
		if (!ge)
			return Access::Join;
		need = Access::Lock;
	}
	return need;
}

Access InterpretAccess(std::uint32_t pc) {
	// Syscalls in interpreted code while the worker may draw: the idle loop jumps to the next
	// CoreTiming event and runs it (classify it like any event); PPSSPP's own return stubs
	// (interrupt/callback/thread return, where a GE interrupt ends and the next list starts) need
	// the queue lock; anything else waits for the worker.
	if (!Busy())
		return Access::Free;
	const std::uint32_t op = Memory::IsValidRange(pc, 4) ? Memory::ReadUnchecked_U32(pc) : 0u;
	if ((op & 0xFC00003Fu) != 0x0000000Cu)
		return Access::Free;
	const HLEFunction *f = GetSyscallFunctionData(MIPSOpcode(op), pc);
	const char *fname = f != nullptr && f->name != nullptr ? f->name : "";
	if (std::strcmp(fname, "_sceKernelIdle") == 0) {
		const CoreTiming::Event *next = CoreTiming::GetFirstEvent();
		return next != nullptr ? EventsAccess(next->time) : Access::Free;
	}
	if (std::strcmp(fname, "__KernelReturnFromInterrupt") == 0 || std::strcmp(fname, "__KernelReturnFromThread") == 0)
		return Access::Lock;
	return Access::Join;
}

bool Start(RecompGeListPolicy policy) {
	if (g_async)
		return false;
	if (const char *env = std::getenv("RECOMP_GE_ASYNC")) {
		if (std::atoi(env) == 0)
			return false;
	}
	g_policy = policy;
	g_async = true;
	g_quit = false;
	g_ppgpuGeLockActive = true;
	g_thread = std::thread(WorkerMain);
	g_ppgpuOnEnqueueHook = &OnEnqueue;
	g_ppgpuBeforeListStartHook = &BeforeListStart;
	g_ppgpuFramebufferDirtyHook = &FramebufferDirty;
	g_ppgpuGpuJobHook = &PostGpuJob;
	g_ppgpuDLQueueHook = &DLQueueHook;
	INFO_LOG(Log::G3D, "Recomp: GE runs on a worker thread");
	return true;
}

void Stop() {
	if (!g_async || !g_thread.joinable())
		return;
	Join();
	g_ppgpuDLQueueHook = nullptr;
	g_ppgpuGpuJobHook = nullptr;
	g_ppgpuFramebufferDirtyHook = nullptr;
	g_ppgpuBeforeListStartHook = nullptr;
	g_ppgpuOnEnqueueHook = nullptr;
	g_ppgpuGeLockActive = false;
	{
		// Jobs still waiting (their lists never finished): run them here.
		std::deque<GpuJob> left;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			left.swap(g_jobs);
		}
		for (auto &job : left)
			job.run();
	}
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_quit = true;
	}
	g_cv.notify_all();
	g_thread.join();
	g_async = false;
}

void LeaveCpuLoop() {
	if (!g_async)
		return;
	Join();
	static double lastLog = 0.0, lastWait = 0.0;
	static std::uint64_t lastPosted = 0, lastSync = 0;
	const double now = time_now_d();
	if (lastLog == 0.0) {
		lastLog = now;
	} else if (now - lastLog >= 5.0) {
		INFO_LOG(Log::G3D, "Recomp GE worker: %llu lists async, %llu sync, emulator waited %.0f%% of the time",
			(unsigned long long)(g_posted - lastPosted), (unsigned long long)(g_sync_runs - lastSync),
			100.0 * (g_wait_s - lastWait) / (now - lastLog));
		lastLog = now;
		lastWait = g_wait_s;
		lastPosted = g_posted;
		lastSync = g_sync_runs;
	}
}

}  // namespace Ge
}  // namespace Recomp
