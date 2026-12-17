#include "Core/Recomp/RecompJit.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "Common/Log.h"
#include "Core/Config.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/Recomp/RecompGe.h"
#include "Core/HLE/HLE.h"
#include "Core/HLE/sceKernelThread.h"
#include "Core/MIPS/MIPS.h"
#include "Core/MIPS/MIPSCodeUtils.h"
#include "Core/MIPS/MIPSTables.h"
#include "Core/MemMap.h"
#include "Core/Recomp/RecompPlugin.h"
#include "Core/System.h"
#include "GPU/GPUState.h"
#include "GPU/GPUCommon.h"
#include "GPU/Common/DrawEngineCommon.h"
#include "GPU/Common/FramebufferManagerCommon.h"
#include "GPU/Common/PpgpuHooks.h"
#include "GPU/Common/VertexDecoderCommon.h"
#include "GPU/GPU.h"

namespace MIPSComp {

namespace {

// ---- the host API handed to the plugin ----

MIPSState *Mips() { return &mipsr4k; }

void HostGetRegs(RecompRegs *r) {
	const MIPSState *m = Mips();
	static_assert(sizeof(m->r) == sizeof(r->gpr), "gpr layout");
	static_assert(sizeof(m->f) == sizeof(r->fpr), "fpr layout");
	static_assert(sizeof(m->v) == sizeof(r->vfpu), "vfpu layout");
	static_assert(sizeof(m->vfpuCtrl) == sizeof(r->vfpu_ctrl), "vfpu ctrl layout");
	memcpy(r->gpr, m->r, sizeof(r->gpr));
	memcpy(r->fpr, m->f, sizeof(r->fpr));
	memcpy(r->vfpu, m->v, sizeof(r->vfpu));
	memcpy(r->vfpu_ctrl, m->vfpuCtrl, sizeof(r->vfpu_ctrl));
	r->hi = m->hi;
	r->lo = m->lo;
	r->pc = m->pc;
	r->fcr31 = (m->fcr31 & ~(1u << 23)) | ((m->fpcond & 1u) << 23);
	r->gpr[0] = 0;
}

void HostSetRegs(const RecompRegs *r) {
	MIPSState *m = Mips();
	memcpy(m->r, r->gpr, sizeof(r->gpr));
	memcpy(m->f, r->fpr, sizeof(r->fpr));
	memcpy(m->v, r->vfpu, sizeof(r->vfpu));
	memcpy(m->vfpuCtrl, r->vfpu_ctrl, sizeof(r->vfpu_ctrl));
	m->hi = r->hi;
	m->lo = r->lo;
	m->pc = r->pc;
	m->fcr31 = r->fcr31 & ~(1u << 23);
	m->fpcond = (r->fcr31 >> 23) & 1u;
}

// What the plugin must do next: hand back control when CoreTiming is due or the core left the CPU.
inline uint32_t ServiceFlags() {
	uint32_t flags = 0;
	if (coreState != CORE_RUNNING_CPU || Mips()->downcount < 0) {
		flags |= RECOMP_FLAG_YIELD;
	}
	if (coreState == CORE_POWERDOWN || coreState == CORE_RUNTIME_ERROR) {
		flags |= RECOMP_FLAG_STOPPED;
	}
	return flags;
}

uint32_t HostSyscall(uint32_t op, uint32_t resumePc) {
	MIPSState *m = Mips();
	m->pc = resumePc;
	if (Recomp::Ge::Active()) {
		// While the GE worker may be drawing: wait for it, or hold the queue lock, as the call needs.
		const Recomp::Ge::Access access = Recomp::Ge::SyscallAccess(op);
		if (access == Recomp::Ge::Access::Join) {
			Recomp::Ge::Join();
		}
		Recomp::Ge::LockScope ge(access == Recomp::Ge::Access::Lock);
		CallSyscall(m, MIPSOpcode(op));
	} else {
		CallSyscall(m, MIPSOpcode(op));
	}
	uint32_t flags = ServiceFlags();
	if (m->pc != resumePc) {
		flags |= RECOMP_FLAG_CONTEXT_CHANGED;
	}
	return flags;
}

uint32_t HostInterpret(RecompHasCodeFn hasCode, void *user, uint32_t maxSteps) {
	MIPSState *m = Mips();
	const uint32_t start = m->pc;
	uint32_t flags = 0;
	for (uint32_t step = 0; step < maxSteps; ++step) {
		if (!m->inDelaySlot && step > 0 && hasCode(user, m->pc)) {
			break;
		}
		if (!Memory::IsValidRange(m->pc, 4)) {
			ERROR_LOG(Log::CPU, "Recomp: interpreter at bad pc %08x (from %08x)", m->pc, start);
			Core_Stop();
			return RECOMP_FLAG_YIELD | RECOMP_FLAG_STOPPED;
		}
		if (Recomp::Ge::Active()) {
			const Recomp::Ge::Access access = Recomp::Ge::InterpretAccess(m->pc);
			if (access == Recomp::Ge::Access::Join) {
				Recomp::Ge::Join();
			}
			Recomp::Ge::LockScope ge(access == Recomp::Ge::Access::Lock);
			m->SingleStep();
		} else {
			m->SingleStep();
		}
		if (!m->inDelaySlot) {
			flags = ServiceFlags();
			if (flags) {
				break;
			}
		}
	}
	return flags | RECOMP_FLAG_CONTEXT_CHANGED;
}

uint32_t HostChargeCycles(int32_t cycles) {
	Mips()->downcount -= cycles;
	return ServiceFlags();
}

int32_t HostSetGeAsync(RecompGeListPolicy policy) {
	return Recomp::Ge::Start(policy) ? 1 : 0;
}

int32_t HostCurrentThread() { return (int32_t)__KernelGetCurThread(); }

const char *HostThreadName(int32_t uid) {
	const char *name = __KernelGetThreadName((SceUID)uid);
	return name ? name : "?";
}

const char *HostHleName(const char *library, uint32_t nid) {
	const char *name = GetHLEFuncName(library, nid);
	return name ? name : "";
}

void HostLog(int level, const char *message) {
	switch (level) {
	case 0: ERROR_LOG(Log::CPU, "Recomp: %s", message); break;
	case 1: WARN_LOG(Log::CPU, "Recomp: %s", message); break;
	case 2: INFO_LOG(Log::CPU, "Recomp: %s", message); break;
	default: DEBUG_LOG(Log::CPU, "Recomp: %s", message); break;
	}
}

void HostStop(const char *message) {
	ERROR_LOG(Log::CPU, "Recomp plugin stopped the game: %s", message);
	Core_Stop();
}

int32_t HostGetInt(const char *key, int32_t def) {
	Recomp::GameSettings *s = Recomp::ActiveSettings();
	return s ? s->GetInt(key, def) : def;
}
float HostGetFloat(const char *key, float def) {
	Recomp::GameSettings *s = Recomp::ActiveSettings();
	return s ? s->GetFloat(key, def) : def;
}
int32_t HostGetBool(const char *key, int32_t def) {
	Recomp::GameSettings *s = Recomp::ActiveSettings();
	return s ? (s->GetBool(key, def != 0) ? 1 : 0) : def;
}

void HostSetDisplayAspect(float aspect) {
	Recomp::SetPluginDisplayAspect(aspect);
}

// ---- the plugin's 2D draw hook (HUD remaps etc.), applied to PPSSPP's through-mode vertices ----

RecompThroughDrawHook g_pluginThroughHook = nullptr;
float g_frameWidth = 480.0f, g_frameHeight = 272.0f;

void ThroughHook(TransformedVertex *verts, int count, int prim) {
	bool remapped = false;
	if (count > 0 && g_pluginThroughHook) {
		RecompThroughDraw draw{};
		draw.prim = prim;
		draw.vertex_count = count;
		draw.min_x = draw.max_x = verts[0].x;
		draw.min_y = draw.max_y = verts[0].y;
		for (int i = 1; i < count; ++i) {
			draw.min_x = std::min(draw.min_x, verts[i].x);
			draw.max_x = std::max(draw.max_x, verts[i].x);
			draw.min_y = std::min(draw.min_y, verts[i].y);
			draw.max_y = std::max(draw.max_y, verts[i].y);
		}
		// The size of the buffer this draw goes to as PPSSPP sees it now (can be bigger than the 480x272 shown).
		draw.frame_width = g_frameWidth;
		draw.frame_height = g_frameHeight;
		if (FramebufferManagerCommon *fbm = gpu->GetFramebufferManagerCommon()) {
			if (VirtualFramebuffer *vfb = fbm->GetCurrentRenderVFB()) {
				draw.frame_width = (float)vfb->width;
				draw.frame_height = (float)vfb->height;
			}
		}
		// The frame is where its 3D went: games often draw the HUD off screen and copy it at the end.
		draw.to_frame = g_ppgpuNonThroughPrims > 0 && (gstate.getFrameBufRawAddress() & 0x1FFFFFu) == (g_ppgpuLast3DTarget & 0x1FFFFFu);
		draw.clear = gstate.isModeClear();
		draw.depth_test = gstate.isDepthTestEnabled();
		draw.depth_write = gstate.isDepthWriteEnabled();
		draw.texture_is_framebuffer = gstate.isTextureMapEnabled() && gstate_c.textureIsFramebuffer;
		draw.textured = gstate.isTextureMapEnabled();
		draw.draws_3d_this_frame = g_ppgpuNonThroughPrims;
		const RecompDrawRemap remap = g_pluginThroughHook(&draw);
		if (remap.apply) {
			for (int i = 0; i < count; ++i) {
				verts[i].y = remap.anchor_y + (verts[i].y - remap.anchor_y) * remap.scale_y;
				if (remap.snap_y) {
					verts[i].y = floorf(verts[i].y + 0.5f);
				}
			}
			g_ppgpuScissorAnchor = remap.anchor_y;
			g_ppgpuScissorScale = remap.scale_y;
			remapped = true;
		}
	}
	if (remapped || g_ppgpuScissorActive) {
		g_ppgpuScissorActive = remapped;
		gstate_c.Dirty(DIRTY_VIEWPORTSCISSOR_STATE);
	}
}

void HostSetThroughDrawHook(RecompThroughDrawHook hook) {
	g_pluginThroughHook = hook;
	g_ppgpuThroughHook = hook ? &ThroughHook : nullptr;
}

RecompHostApi MakeHostApi() {
	RecompHostApi api{};
	api.abi_version = RECOMP_ABI_VERSION;
	api.struct_size = sizeof(api);
	api.ram = Memory::base + 0x08000000u;
	api.vram = Memory::base + 0x04000000u;
	api.ram_size = Memory::g_MemorySize;
	api.get_regs = &HostGetRegs;
	api.set_regs = &HostSetRegs;
	api.syscall = &HostSyscall;
	api.interpret = &HostInterpret;
	api.charge_cycles = &HostChargeCycles;
	api.current_thread = &HostCurrentThread;
	api.thread_name = &HostThreadName;
	api.hle_name = &HostHleName;
	api.log = &HostLog;
	api.stop = &HostStop;
	api.get_int = &HostGetInt;
	api.get_float = &HostGetFloat;
	api.get_bool = &HostGetBool;
	api.set_display_aspect = &HostSetDisplayAspect;
	api.set_through_draw_hook = &HostSetThroughDrawHook;
	api.set_ge_async = &HostSetGeAsync;
	return api;
}

// ---- the CPU core ----

class RecompJit : public JitInterface {
public:
	RecompJit(MIPSState *mips, Recomp::Plugin *plugin) : mips_(mips), plugin_(plugin) {}
	~RecompJit() override {
		Recomp::Ge::Stop();
		if (plugin_->initialized && plugin_->shutdown) {
			plugin_->shutdown();
		}
		plugin_->initialized = false;
		HostSetThroughDrawHook(nullptr);
		Recomp::SetPluginDisplayAspect(0.0f);
	}

	void RunLoopUntil(u64 globalticks) override {
		// Like the IR dispatcher: PPSSPP's loop around the CPU is CoreTiming::Advance, then run guest code
		// until the downcount runs out or the core state changes. The plugin returns when a host call told
		// it to (RECOMP_FLAG_YIELD), which is exactly those two conditions.
		if (!started_) {
			started_ = true;
			usable_ = Start();
		}
		if (!usable_) {
			MIPSInterpret_RunUntil(mips_, globalticks);
			return;
		}
		while (mips_->inDelaySlot) {
			// A delay slot cannot be entered through the plugin: step out of it first.
			mips_->SingleStep();
		}
		// Whatever ends this loop (frame end, pause, exit), PPSSPP then touches the GPU from this thread:
		// the GE worker must be idle by then.
		struct LeaveLoop {
			~LeaveLoop() { Recomp::Ge::LeaveCpuLoop(); }
		} leaveLoop;
		while (true) {
			if (Recomp::Ge::Active()) {
				Recomp::Ge::ReplayDeferred();
			}
			// Events about to fire may touch the GPU (wait for the worker) or only the GE queue (take its lock).
			const Recomp::Ge::Access need = Recomp::Ge::Busy() ? Recomp::Ge::EventsAccess((int64_t)CoreTiming::GetTicks(mips_))
			                                                   : Recomp::Ge::Access::Free;
			if (need == Recomp::Ge::Access::Join) {
				Recomp::Ge::Join();
			}
			{
				Recomp::Ge::LockScope ge(need == Recomp::Ge::Access::Lock);
				CoreTiming::Advance(mips_);
			}
			if (coreState != CORE_RUNNING_CPU) {
				break;
			}
			plugin_->run();
		}
	}

	void RunDowncount() override {
		// The Media Engine runs on the IR interpreter (MIPSState::Init); never reached for the main CPU.
	}

	bool DescribeCodePtr(const u8 *ptr, std::string &name) override { return false; }
	bool CodeInRange(const u8 *ptr) const override { return false; }
	const u8 *GetDispatcher() const override { return nullptr; }
	const u8 *GetCrashHandler() const override { return nullptr; }
	const u8 *GetCodeBase() const override { return nullptr; }
	JitBlockCacheDebugInterface *GetBlockCacheDebugInterface() override { return nullptr; }

	// Recompiled code is fixed: a game that writes code at runtime (overlays, self-modifying code) runs
	// that through the interpreter fallback, which always reads current memory.
	void InvalidateCacheAt(u32 em_address, int length = 4) override {}
	void InvalidateCacheExcept(const std::vector<std::pair<u32, u32>> &keep) override {}
	void DoState(PointerWrap &p) override { DoDummyJitState(p, mips_); }
	void Compile(u32 em_address) override {}
	void ClearCache() override {}
	void UpdateFCR31() override {}

private:
	bool Start() {
		// The plugin keeps the pointer for as long as it runs.
		static RecompHostApi api;
		api = MakeHostApi();
		if (plugin_->init(&api) != 0) {
			ERROR_LOG(Log::CPU, "Recomp plugin %s failed to initialise; running the game on the interpreter", plugin_->Name());
			return false;
		}
		plugin_->initialized = true;
		INFO_LOG(Log::CPU, "Recomp plugin %s running the CPU", plugin_->Name());
		return true;
	}

	MIPSState *mips_;
	Recomp::Plugin *plugin_;
	bool started_ = false;
	bool usable_ = false;
};

}  // namespace

JitInterface *CreateRecompJit(MIPSState *mipsState) {
	Recomp::Plugin *plugin = Recomp::ActivePlugin();
	if (!plugin) {
		return nullptr;
	}
	return new RecompJit(mipsState, plugin);
}

}  // namespace MIPSComp
