// The "Recompiled" settings tab: the master switch for recompiled game plugins, and, for a game that has
// a plugin, the options that plugin declares (aspect ratio and so on), kept per game.

#include <string>

#include "Common/Data/Text/I18n.h"
#include "Common/Data/Text/Parsers.h"
#include "Common/StringUtils.h"
#include "Core/Config.h"
#include "Core/Recomp/RecompPlugin.h"
#include "Core/ELF/ParamSFO.h"
#include "Core/System.h"
#include "UI/SettingsPage.h"
#include "UI/Settings/MainSettingsPages.h"

void BuildRecompiledSettings(SettingsPage *page, const std::string &gameIdIn) {
	using namespace Recomp;

	// From the game's own settings screen it is known; from the global one, the running game counts.
	std::string gameId = gameIdIn;
	if (gameId.empty() && PSP_IsInited()) {
		gameId = g_paramSFO.GetDiscID();
	}

	page->Header("Recompiled games");
	page->Setting(&g_Config.bRecompiled);
	page->Description(SettingText::Raw("Plays games that have a recompiled version (a plugin) on it instead of PPSSPP's own CPU emulation. Everything else, including graphics and controls, stays PPSSPP. Applies the next time a game starts."));

	ScanPlugins();
	GameSettings *settings = gameId.empty() ? nullptr : SettingsForGame(gameId);
	if (!settings) {
		if (Plugins().empty()) {
			page->Info(SettingText::Raw("Plugins"), "none installed");
		}
		for (const auto &plugin : Plugins()) {
			page->Info(SettingText::Raw(plugin->Name()), plugin->gameIds.empty() ? "" : plugin->gameIds.front());
		}
		if (!gameId.empty()) {
			page->Description(SettingText::Raw("This game has no recompiled version."));
		} else {
			page->Description(SettingText::Raw("Open a game's settings to change its recompiled options."));
		}
		return;
	}

	page->Header(SettingText::Raw(settings->plugin->Name()));
	page->Bool(&settings->enabled, SettingText::Raw("Use the recompiled version of this game"))
		.Enabled(&g_Config.bRecompiled)
		.OnChange([settings](UI::EventParams &) { settings->Save(); });

	for (const SettingDef &def : settings->plugin->defs) {
		if (def.kind == SettingKind::Header) {
			page->Header(SettingText::Raw(def.label.c_str()));
			continue;
		}
		SettingValue &value = settings->values[def.key];
		auto changed = [settings](UI::EventParams &) {
			settings->Save();
			NotifySettingsChanged();
		};
		SettingItem *item = nullptr;
		switch (def.kind) {
		case SettingKind::Bool:
			item = &page->Bool(&value.b, SettingText::Raw(def.label.c_str()));
			break;
		case SettingKind::Choice: {
			std::vector<std::string> values;
			for (size_t i = 0; i < def.choices.size(); ++i) {
				values.push_back(StringFromFormat("%d", (int)i));
			}
			item = &page->Setting(&value.choice, def.choices, values);
			item->text = SettingText::Raw(def.label.c_str());
			break;
		}
		case SettingKind::Int:
			item = &page->IntSlider(&value.i, def.minInt, def.maxInt, SettingText::Raw(def.label.c_str()));
			item->Default(def.defInt).Step(def.stepInt);
			item->units = def.units;
			break;
		case SettingKind::Float:
			item = &page->FloatSlider(&value.f, def.minFloat, def.maxFloat, SettingText::Raw(def.label.c_str()));
			item->fDefaultValue = def.defFloat;
			item->fStep = def.stepFloat;
			item->units = def.units;
			break;
		default:
			continue;
		}
		item->Enabled(&settings->enabled);
		item->OnChange(changed);
		if (!def.hint.empty()) {
			item->Hint(SettingText::Raw(def.hint.c_str()));
		}
	}
}
