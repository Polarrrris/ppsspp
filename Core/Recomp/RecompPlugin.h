// Recompiled-game plugins: discovery, loading, and the per-game settings they describe.
// See RecompPluginAbi.h for the plugin side and RecompJit.h for how the CPU hook runs them.
#pragma once

#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "Core/Recomp/RecompPluginAbi.h"

class Path;

namespace Recomp {

enum class SettingKind { Header, Bool, Choice, Int, Float };

// One entry of a plugin's settings schema (RecompPluginInfo::settings_json).
struct SettingDef {
	SettingKind kind = SettingKind::Header;
	std::string key;
	std::string label;
	std::string hint;
	std::vector<std::string> choices;  // Choice
	int defInt = 0, minInt = 0, maxInt = 100, stepInt = 1;
	float defFloat = 0.0f, minFloat = 0.0f, maxFloat = 1.0f, stepFloat = 0.1f;
	bool defBool = false;
	std::string units;
};

// The current value of one setting. Lives as long as the game's settings object, so the settings UI
// can point its controls at the members.
struct SettingValue {
	bool b = false;
	int i = 0;
	float f = 0.0f;
	std::string choice;  // Choice, as the index in text: what the UI's string choice edits
};

struct Plugin {
	std::string path;
	void *handle = nullptr;
	const RecompPluginInfo *info = nullptr;
	std::vector<std::string> gameIds;
	std::deque<SettingDef> defs;
	RecompPluginInitFn init = nullptr;
	RecompPluginRunFn run = nullptr;
	RecompPluginSettingsChangedFn settingsChanged = nullptr;
	RecompPluginShutdownFn shutdown = nullptr;
	bool initialized = false;

	const char *Name() const { return info && info->name ? info->name : path.c_str(); }
};

// One game's settings: the plugin's schema values plus the master switch.
struct GameSettings {
	std::string gameId;
	const Plugin *plugin = nullptr;
	bool enabled = true;  // use the recompiled version of this game at all
	std::map<std::string, SettingValue> values;

	void ResetToDefaults();
	void Load();
	void Save() const;
	// Choice values are kept as text for the UI; this syncs them to/from the typed members.
	int GetInt(const std::string &key, int def) const;
	float GetFloat(const std::string &key, float def) const;
	bool GetBool(const std::string &key, bool def) const;
};

// Looks for plugins in <memstick>/PSP/SYSTEM/recomp/plugins, next to the executable
// (recomp-plugins/) and in $PPSSPP_RECOMP_PLUGINS (':'-separated). Cheap to call again.
void ScanPlugins();
const std::vector<std::unique_ptr<Plugin>> &Plugins();
Plugin *FindPluginForGame(const std::string &gameId);

// The settings object for a game (loaded from disk on first use, kept for the session).
GameSettings *SettingsForGame(const std::string &gameId);

// Whether this game should run recompiled: the global switch, a plugin for it, and its own switch.
// Called while the game boots, before the CPU core is chosen.
bool ShouldUseRecompiled(const std::string &gameId);

// The running game: set by the boot hook, read by RecompJit and the host API.
void SetActiveGame(const std::string &gameId);
GameSettings *ActiveSettings();
Plugin *ActivePlugin();

// Tells the running plugin its settings changed (the settings screen calls it).
void NotifySettingsChanged();

// Display aspect the plugin asked for (width/height; 0 = the frame's own). Applied to frames drawn by the GPU
// (not to movies the game decodes itself), see PresentationCommon.
float PluginDisplayAspect();
void SetPluginDisplayAspect(float aspect);
// sceDisplay's flip reports which buffer is shown: GE-drawn frames (VRAM) get the plugin's aspect.
void NoteDisplayedFramebuffer(unsigned int address);
// 1.0 when nothing is asked for; else shown aspect relative to 480:272.
float DisplayAspectAdjust();

}  // namespace Recomp
