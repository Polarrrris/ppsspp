#include "Core/Recomp/RecompPlugin.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "Common/Data/Format/IniFile.h"
#include "Common/Data/Format/JSONReader.h"
#include "Common/File/DirListing.h"
#include "Common/File/FileUtil.h"
#include "Common/File/Path.h"
#include "Common/Log.h"
#include "Common/StringUtils.h"
#include "Core/Config.h"
#include "Core/System.h"

namespace Recomp {

namespace {

std::vector<std::unique_ptr<Plugin>> g_plugins;
std::map<std::string, std::unique_ptr<GameSettings>> g_settings;
std::string g_activeGame;
float g_pluginAspect = 0.0f;
float g_frameAspect = 0.0f;  // what the shown frame gets: the plugin's for GE-drawn ones
std::mutex g_mutex;

void *OpenLibrary(const char *path) {
#if defined(_WIN32)
	return (void *)LoadLibraryA(path);
#else
	return dlopen(path, RTLD_NOW | RTLD_LOCAL);
#endif
}

void *Symbol(void *handle, const char *name) {
#if defined(_WIN32)
	return (void *)GetProcAddress((HMODULE)handle, name);
#else
	return dlsym(handle, name);
#endif
}

void ParseSchema(Plugin *plugin) {
	const char *text = plugin->info->settings_json;
	if (!text || !*text) {
		return;
	}
	json::JsonReader reader(text, strlen(text));
	if (!reader.ok()) {
		WARN_LOG(Log::System, "Recomp plugin %s: settings_json does not parse", plugin->Name());
		return;
	}
	const JsonNode *list = reader.root().getArray("settings");
	if (!list) {
		return;
	}
	for (const JsonNode *n : list->value) {
		if (n->value.getTag() != JSON_OBJECT) {
			continue;
		}
		json::JsonGet item(n->value);
		SettingDef def;
		const char *type = item.getStringOr("type", "header");
		def.key = item.getStringOr("key", "");
		def.label = item.getStringOr("label", def.key.c_str());
		def.hint = item.getStringOr("hint", "");
		def.units = item.getStringOr("units", "");
		if (!strcmp(type, "bool")) {
			def.kind = SettingKind::Bool;
			def.defBool = item.getBoolOr("default", false);
		} else if (!strcmp(type, "choice")) {
			def.kind = SettingKind::Choice;
			def.defInt = item.getInt("default", 0);
			if (const JsonNode *choices = item.getArray("choices")) {
				for (const JsonNode *c : choices->value) {
					if (c->value.getTag() == JSON_STRING) {
						def.choices.push_back(c->value.toString());
					}
				}
			}
			if (def.choices.empty()) {
				continue;
			}
		} else if (!strcmp(type, "int")) {
			def.kind = SettingKind::Int;
			def.defInt = item.getInt("default", 0);
			def.minInt = item.getInt("min", 0);
			def.maxInt = item.getInt("max", 100);
			def.stepInt = std::max(1, item.getInt("step", 1));
		} else if (!strcmp(type, "float")) {
			def.kind = SettingKind::Float;
			def.defFloat = (float)item.getFloat("default", 0.0);
			def.minFloat = (float)item.getFloat("min", 0.0);
			def.maxFloat = (float)item.getFloat("max", 1.0);
			def.stepFloat = (float)item.getFloat("step", 0.1);
		} else {
			def.kind = SettingKind::Header;
		}
		if (def.kind != SettingKind::Header && def.key.empty()) {
			continue;
		}
		plugin->defs.push_back(std::move(def));
	}
}

Plugin *LoadPlugin(const Path &file) {
	for (const auto &p : g_plugins) {
		if (p->path == file.ToString()) {
			return p.get();
		}
	}
	void *handle = OpenLibrary(file.c_str());
	if (!handle) {
		WARN_LOG(Log::System, "Recomp plugin %s: cannot load", file.c_str());
		return nullptr;
	}
	auto infoFn = (RecompPluginInfoFn)Symbol(handle, "recomp_plugin_info");
	auto initFn = (RecompPluginInitFn)Symbol(handle, "recomp_plugin_init");
	auto runFn = (RecompPluginRunFn)Symbol(handle, "recomp_plugin_run");
	if (!infoFn || !initFn || !runFn) {
		WARN_LOG(Log::System, "Recomp plugin %s: missing exports", file.c_str());
		return nullptr;
	}
	const RecompPluginInfo *info = infoFn();
	if (!info || info->abi_version != RECOMP_ABI_VERSION) {
		WARN_LOG(Log::System, "Recomp plugin %s: ABI %u, expected %u", file.c_str(), info ? info->abi_version : 0, (unsigned)RECOMP_ABI_VERSION);
		return nullptr;
	}
	auto plugin = std::make_unique<Plugin>();
	plugin->path = file.ToString();
	plugin->handle = handle;
	plugin->info = info;
	plugin->init = initFn;
	plugin->run = runFn;
	plugin->settingsChanged = (RecompPluginSettingsChangedFn)Symbol(handle, "recomp_plugin_settings_changed");
	plugin->shutdown = (RecompPluginShutdownFn)Symbol(handle, "recomp_plugin_shutdown");
	for (const char *const *id = info->game_ids; id && *id; ++id) {
		plugin->gameIds.push_back(*id);
	}
	ParseSchema(plugin.get());
	INFO_LOG(Log::System, "Recomp plugin: %s (%d games, %d settings)", plugin->Name(), (int)plugin->gameIds.size(), (int)plugin->defs.size());
	g_plugins.push_back(std::move(plugin));
	return g_plugins.back().get();
}

void ScanDirectory(const Path &dir) {
	std::vector<File::FileInfo> files;
	if (!File::GetFilesInDir(dir, &files, "so:dll:dylib")) {
		return;
	}
	for (const File::FileInfo &f : files) {
		if (!f.isDirectory) {
			LoadPlugin(f.fullName);
		}
	}
}

Path SettingsFile(const std::string &gameId) {
	return GetSysDirectory(DIRECTORY_SYSTEM) / "recomp" / (gameId + ".ini");
}

}  // namespace

void ScanPlugins() {
	std::lock_guard<std::mutex> lock(g_mutex);
	ScanDirectory(GetSysDirectory(DIRECTORY_SYSTEM) / "recomp" / "plugins");
	ScanDirectory(File::GetExeDirectory() / "recomp-plugins");
	if (const char *env = getenv("PPSSPP_RECOMP_PLUGINS")) {
		std::vector<std::string> dirs;
		SplitString(env, ':', dirs);
		for (const std::string &d : dirs) {
			if (!d.empty()) {
				ScanDirectory(Path(d));
			}
		}
	}
}

const std::vector<std::unique_ptr<Plugin>> &Plugins() {
	return g_plugins;
}

Plugin *FindPluginForGame(const std::string &gameId) {
	if (gameId.empty()) {
		return nullptr;
	}
	for (const auto &p : g_plugins) {
		if (std::find(p->gameIds.begin(), p->gameIds.end(), gameId) != p->gameIds.end()) {
			return p.get();
		}
	}
	return nullptr;
}

void GameSettings::ResetToDefaults() {
	enabled = true;
	if (!plugin) {
		return;
	}
	for (const SettingDef &def : plugin->defs) {
		if (def.kind == SettingKind::Header) {
			continue;
		}
		SettingValue &v = values[def.key];
		v.b = def.defBool;
		v.i = def.defInt;
		v.f = def.defFloat;
		if (def.kind == SettingKind::Choice) {
			v.i = std::clamp(def.defInt, 0, (int)def.choices.size() - 1);
			v.choice = StringFromFormat("%d", v.i);
		}
	}
}

void GameSettings::Load() {
	ResetToDefaults();
	IniFile ini;
	if (!ini.Load(SettingsFile(gameId))) {
		return;
	}
	Section *section = ini.GetOrCreateSection("Recompiled");
	section->Get("Enabled", &enabled);
	for (const SettingDef &def : plugin->defs) {
		if (def.kind == SettingKind::Header) {
			continue;
		}
		SettingValue &v = values[def.key];
		switch (def.kind) {
		case SettingKind::Bool: section->Get(def.key, &v.b); break;
		case SettingKind::Int: section->Get(def.key, &v.i); v.i = std::clamp(v.i, def.minInt, def.maxInt); break;
		case SettingKind::Float: section->Get(def.key, &v.f); v.f = std::clamp(v.f, def.minFloat, def.maxFloat); break;
		case SettingKind::Choice:
			section->Get(def.key, &v.i);
			v.i = std::clamp(v.i, 0, (int)def.choices.size() - 1);
			v.choice = StringFromFormat("%d", v.i);
			break;
		default: break;
		}
	}
}

void GameSettings::Save() const {
	if (!plugin) {
		return;
	}
	IniFile ini;
	ini.Load(SettingsFile(gameId));  // keep what we do not know
	Section *section = ini.GetOrCreateSection("Recompiled");
	section->Set("Enabled", enabled);
	for (const SettingDef &def : plugin->defs) {
		if (def.kind == SettingKind::Header) {
			continue;
		}
		auto it = values.find(def.key);
		if (it == values.end()) {
			continue;
		}
		const SettingValue &v = it->second;
		switch (def.kind) {
		case SettingKind::Bool: section->Set(def.key, v.b); break;
		case SettingKind::Int: section->Set(def.key, v.i); break;
		case SettingKind::Float: section->Set(def.key, v.f); break;
		case SettingKind::Choice: section->Set(def.key, atoi(v.choice.c_str())); break;
		default: break;
		}
	}
	const Path file = SettingsFile(gameId);
	File::CreateFullPath(file.NavigateUp());
	ini.Save(file);
}

int GameSettings::GetInt(const std::string &key, int def) const {
	auto it = values.find(key);
	if (it == values.end()) {
		return def;
	}
	// Choices are edited as text; the UI keeps v.choice, the typed member follows it here.
	for (const SettingDef &d : plugin->defs) {
		if (d.key == key && d.kind == SettingKind::Choice) {
			return atoi(it->second.choice.c_str());
		}
	}
	return it->second.i;
}

float GameSettings::GetFloat(const std::string &key, float def) const {
	auto it = values.find(key);
	return it == values.end() ? def : it->second.f;
}

bool GameSettings::GetBool(const std::string &key, bool def) const {
	auto it = values.find(key);
	return it == values.end() ? def : it->second.b;
}

GameSettings *SettingsForGame(const std::string &gameId) {
	std::lock_guard<std::mutex> lock(g_mutex);
	auto it = g_settings.find(gameId);
	if (it != g_settings.end()) {
		return it->second.get();
	}
	Plugin *plugin = FindPluginForGame(gameId);
	if (!plugin) {
		return nullptr;
	}
	auto s = std::make_unique<GameSettings>();
	s->gameId = gameId;
	s->plugin = plugin;
	s->Load();
	GameSettings *raw = s.get();
	g_settings[gameId] = std::move(s);
	return raw;
}

bool ShouldUseRecompiled(const std::string &gameId) {
	if (!g_Config.bRecompiled) {
		return false;
	}
	ScanPlugins();
	GameSettings *s = SettingsForGame(gameId);
	return s && s->enabled;
}

void SetActiveGame(const std::string &gameId) {
	g_activeGame = gameId;
	g_pluginAspect = 0.0f;
	g_frameAspect = 0.0f;
}

GameSettings *ActiveSettings() {
	return g_activeGame.empty() ? nullptr : SettingsForGame(g_activeGame);
}

Plugin *ActivePlugin() {
	return FindPluginForGame(g_activeGame);
}

void NotifySettingsChanged() {
	Plugin *p = ActivePlugin();
	if (p && p->initialized && p->settingsChanged) {
		p->settingsChanged();
	}
}

float PluginDisplayAspect() {
	return g_pluginAspect;
}

void SetPluginDisplayAspect(float aspect) {
	g_pluginAspect = aspect > 0.0f ? aspect : 0.0f;
}

void NoteDisplayedFramebuffer(unsigned int address) {
	const bool geFrame = (address & 0x0F000000u) == 0x04000000u;
	g_frameAspect = geFrame ? g_pluginAspect : 0.0f;
}

float DisplayAspectAdjust() {
	return g_frameAspect > 0.0f ? g_frameAspect / (480.0f / 272.0f) : 1.0f;
}

}  // namespace Recomp
