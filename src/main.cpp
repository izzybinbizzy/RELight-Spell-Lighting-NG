// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU
// General Public License as published by the Free Software Foundation, either version 3 of the License,
// or (at your option) any later version. See LICENSE.
//
// What it does: RE::Light lights the spells, sprays, beams and enchantments through the configs this mod's installer puts
// down; this DLL does what RE::Light has no route for - once, when the game has finished loading its plugins, and then every
// frame through its hooks (Hooks.cpp):
//   - a hand light for every spell whose casting art a layer lights, and an automatic one for a spell no layer lights
//     (HandLights.cpp); off Community Shaders a twin of each lights the ground (GroundLights.cpp);
//   - a weapon's or staff's own light while it is drawn (Held.cpp); the sprays' and beams' light records kept to them (Streams.cpp);
//   - the body glow while casting: a light on art the game hangs on an actor - a cloak, a heal (BodyLights.cpp);
//   - one ward, one dome (Wards.cpp); VAER Reborn's swirls given back (VaerSwirls.cpp);
//   - the menu's switches, Brightness and Reach, "Hand lights for", and the fading module.
// Every choice is a setting in the menu (SKSE Menu Framework - the only menu this mod has); the few values the menu does not
// show are in the one advanced settings file (Fade::Tuning, registered below).
//
// THE FILES, AND WHAT EACH ONE IS FOR
//   main.cpp        this file - the order of work, and the SKSE messages
//   Hooks.cpp       the hooks
//   Lighting.cpp    Community Shaders, ENB or Vanilla - found by itself (Illuminated's, the same tests)
//   Data.cpp        the data files the installer put down: what this mod lights, its switches, its streams
//   Settings.cpp    the settings file
//   Options.cpp     the switches - an option's lights put out while the game runs
//   Brightness.cpp  our own brightness slider, which scales this mod's lights and nothing else
//   Streams.cpp     sprays, breath shouts and beams: RE::Light lights them, the menu reaches their lights
//   Held.cpp        a weapon's own light while it is drawn (RE::Light reaches a weapon in the hand only by enchantment),
//                   made and registered the ReLight way (MakeOwnLight)
//   BodyLights.cpp  the body glow while casting: a light on art the game hangs on an actor (Truman's way, the held lights' code)
//   Wards.cpp       one ward, one dome, and the ward color pick - all left to Dynamic Wards when it is loaded
//   HandLights.cpp  the light on the caster's hands, made in memory - no plugin, no script
//   GroundLights.cpp off Community Shaders, a twin of each hand light that lights the ground (Illuminated's)
//   Keep.cpp        the one place a light the game made is held for the lists above, and let go when it leaves the game
//   DataText.h      the data files' line reader, game-free (tested; relightgen.py read_data_text is its twin)
//   Plugin.h        what the files share; PCH.h what they all include; LightKit.h and LightMath.h the small helpers
//                   Illuminated carries too
//   MenuStyle.h, Translation.h, SKSEMenuFramework.h  the shared menu look and translation (word for word in our other
//                   plugins), and SKSE Menu Framework's own header
//   VaerSwirls.cpp  once at data loaded: VAER Reborn's own effects get its art and shader back where a later plugin
//                   replaced them, Thaumaturgy's own enchantment effects wear VAER's swirl, and .dds.dds shader textures
//                   find their file
//   Fade*.cpp       the fading module (the same code as Illuminated's; FadeConfig.h and FadeDevBench.cpp are this mod's
//                   parts): weapon and staff lights follow their charge, a spell's hand light your magicka - its own
//                   settings, rules, pages
//   Menu.cpp        the settings page, in SKSE Menu Framework's Mod Control Panel
//   DevBench.cpp    inspect kind=relight and the tool relight.control, when DevBench is loaded (optional; Illuminated's way);
//                   DevBenchGlue.h and DevBenchAPI.* are the shared copies (master: Tools\Shared Plugin Code)

#include "EngineFixesCheck.h"
#include "BeamRow.h"
#include "Fade.h"
#include "EffectElements.h"
#include "GroundElement.h"
#include "Plugin.h"
#include "HandMerge.h"
#include "RuntimeGuard.h"
#include "ShieldWardWatch.h"
#include "StaffFired.h"
#include "StrangeRunes.h"

namespace
{
	// ------------------------------------------------------------------ order of work
	void LoadEverything()
	{
		const auto loadStarted = std::chrono::steady_clock::now();
		// the advanced settings file's own values - read with the fading module's, in Fade::OnDataLoaded
		Fade::Tuning::Register("General", "NearbyDistance", 2800.0f, 300.0f, 30000.0f,
			"How far from the player other casters' hand lights are lit when Hand lights for is set to Everyone nearby, in game units.", Plugin::gNearby);
		Fade::Tuning::Register("Vanilla and ENB", "GroundLights", 1.0f, 0.0f, 1.0f,
			"1 lets a hand light light the ground around it too without Community Shaders; 0 turns that off.", Plugin::gGroundLightsOn);
		Fade::Tuning::Register("Vanilla and ENB", "VanillaColorStrength", 1.4f, 0.5f, 3.0f,
			"Vanilla and ENB: how strong a light's color is; 1 is as made, higher is deeper, lower is paler.", Plugin::gVanillaSaturation);
		Fade::Tuning::Register("Vanilla and ENB", "VanillaBrightness", 1.35f, 0.5f, 3.0f,
			"Vanilla only: how bright every light is before the Brightness slider; 1 is as made.", Plugin::gVanillaStrength);
		// read on every game so the one shipped file can carry it; only Skyrim VR uses it, as in Illuminated
		Fade::Tuning::Register("Vanilla and ENB", "GroundLightAtVRHand", 0.0f, 0.0f, 1.0f,
			"Skyrim VR only: 1 hangs a hand's ground light at the VR hand, 0 at the body's hand.", Plugin::gGroundLightVRHand);
		// the rows along streams, sprays and bolts (BeamRow.h, the same in both mods)
		Fade::Tuning::Register("Streams and Rows", "RowSpacing", 70.0f, 20.0f, 400.0f,
			"The most space between two lights in a stream's row, in game units; smaller gives more lights, closer together.", BeamRow::gTune.spacing);
		Fade::Tuning::Register("Streams and Rows", "RowLightsWithoutShaders", 5.0f, 1.0f, 20.0f,
			"How many lights a stream's row may have without Community Shaders; more can leave the ground lit only near the hands.", BeamRow::gTune.plainLights);
		Fade::Tuning::Register("Streams and Rows", "RowStrengthVanilla", 1.1f, 0.1f, 3.0f,
			"How bright a stream's row is on Vanilla, compared with Community Shaders.", BeamRow::gTune.vanilla);
		Fade::Tuning::Register("Streams and Rows", "RowStrengthENB", 0.5f, 0.1f, 3.0f,
			"How bright a stream's row is on ENB, compared with Community Shaders.", BeamRow::gTune.enb);
		Fade::Tuning::Register("Streams and Rows", "CloudReachShaders", 3.0f, 1.0f, 6.0f,
			"How far the light of a lingering spell cloud (Ice Storm) reaches on Community Shaders, times its row's reach.", BeamRow::gTune.cloudReachShaders);
		// VAE Reborn's swirls (his "add an option for vaer swirls ... to change it's brightness"; VaerSwirls.cpp)
		Fade::Tuning::Register("Enchanted Weapons", "VAERebornEffects", 4.0f, 0.0f, 4.0f,
			"How bright VAE Reborn's enchantment effects (the swirls on the blade) are: 1 is VAE Reborn's own, 4 this mod's brighter look, 0 hides the swirls. "
			"Needs the VAER Reborn switch on; a weapon already drawn changes when drawn again.",
			Plugin::gVaeEffects);
		// spells left on the ground (GroundElement.h, the same in both mods): one reach, then a strength and a reach per element
		Fade::Tuning::Register("Ground Effects", "GroundReach", 1.0f, 0.25f, 3.0f,
			"How far the light of every spell left on the ground reaches, compared with now; on top of the Reach slider.", GroundElement::gTune.reach);
		Fade::Tuning::Register("Ground Effects", "FireStrength", 1.0f, 0.0f, 3.0f,
			"How bright fire left on the ground is (walls of fire, burning ground), on top of the Ground effects strength; 0 puts it out.", GroundElement::gTune.strength[1]);
		Fade::Tuning::Register("Ground Effects", "FireReach", 1.0f, 0.25f, 3.0f,
			"How far fire left on the ground reaches, on top of GroundReach.", GroundElement::gTune.elementReach[1]);
		Fade::Tuning::Register("Ground Effects", "FrostStrength", 1.0f, 0.0f, 3.0f,
			"How bright frost left on the ground is (walls of frost), on top of the Ground effects strength; 0 puts it out.", GroundElement::gTune.strength[2]);
		Fade::Tuning::Register("Ground Effects", "FrostReach", 1.0f, 0.25f, 3.0f,
			"How far frost left on the ground reaches, on top of GroundReach.", GroundElement::gTune.elementReach[2]);
		Fade::Tuning::Register("Ground Effects", "ShockStrength", 1.0f, 0.0f, 3.0f,
			"How bright lightning left on the ground is (walls of storms, lightning storms), on top of the Ground effects strength; 0 puts it out.", GroundElement::gTune.strength[3]);
		Fade::Tuning::Register("Ground Effects", "ShockReach", 1.0f, 0.25f, 3.0f,
			"How far lightning left on the ground reaches, on top of GroundReach.", GroundElement::gTune.elementReach[3]);
		Fade::Tuning::Register("Ground Effects", "OtherStrength", 1.0f, 0.0f, 3.0f,
			"How bright every other spell left on the ground is (poison, wind and the rest), on top of the Ground effects strength; 0 puts it out.", GroundElement::gTune.strength[0]);
		Fade::Tuning::Register("Ground Effects", "OtherReach", 1.0f, 0.25f, 3.0f,
			"How far every other spell left on the ground reaches, on top of GroundReach.", GroundElement::gTune.elementReach[0]);
		Plugin::LoadSettings(false);  // the art picks and Dynamic Lighting decide which data files count
		Plugin::FixDynamicLighting();
		Plugin::LoadData();
		StaffFired::Note();      // which staff carries each enchantment: a staff's bolt names no weapon (Rows.cpp FiredChoice)
		Plugin::LoadSettings();  // again: the option switches need the options the data made
		Plugin::ReadLighting();  // before the hand lights: off Community Shaders they are drawn plain
		// the element each model's own magic effects give it (keywords, else resist values): the nature switches ask it first
		SKSE::log::info("effect elements: {} model(s) take their element from the game's own records", EffectElements::Build());
		Plugin::RaiseStreamLights();  // 2.3: the sprays' and bolts' raised copies - before the hand lights remember each effect's own light
		// a Choose Your Own Color change reaches a spray already in flight: the sliders' walk wears it (Brightness.cpp Apply)
		Fade::Items::ListenChoices([]() { Plugin::NoteSliderLook(); });
		Plugin::ApplyWards("data loaded");  // before the hand lights: a silenced ward effect must not get one
		Plugin::FindStrangeRunes();         // before the hand lights: with its switch on they step aside
		Plugin::MakeHandLights();
		Plugin::VaerSwirls();       // after LoadData: it needs to know whether the VAER Reborn option is installed
		LightKit::FleshFx::Find();  // which flesh spells wear FleshFX's look: their lights take its hue (Brightness.cpp)
		Plugin::InstallLateHooks();
		Plugin::WatchEvents();    // the weapon draws and her cell changes that the held lights and the weapon-light give-back wait for
		Plugin::WatchHerHands();  // her own draws and sheathes wake the Flame Thrall's glow while put away (SheathedGlow.cpp)
		Plugin::MakeBurnEmGlobal();
		Plugin::WatchBurningBanners();  // Burn'em Banners: a burning banner wears our fire light (BurningBanners.cpp)
		Plugin::WatchRadiantBow();      // Radiant Bow: our lights on its bow and Sky Rune follow its color picks (RadiantBowColors.cpp)
		Plugin::RegisterMenu();
		Fade::OnDataLoaded();  // after the menu: its two pages go under our section, after ours
		Plugin::RegisterMenuTail();
		SKSE::log::info("done in {:.1f} ms",
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - loadStarted).count());
	}

	// an exception never leaves into the game: one thrown by the load work (a file it cannot read, memory) is logged, and
	// what already ran keeps its work
	void OnDataLoaded()
	{
		try {
			LoadEverything();
		} catch (const std::exception& e) {
			SKSE::log::critical(
				"the data-load work stopped part way: {} - what ran before it keeps its work, the rest is not "
				"done this session",
				e.what());
			LightKit::Guarded("Strange Runes' lights given back", []() { StrangeRunes::GiveBack(); });
		}
	}

	// the old game's twins, body, held and row lights and the fading let go: at a load, and at a new game (it has no
	// kPreLoadGame)
	void ForgetOldGame()
	{
		Plugin::TakeEnbShaderLights();  // once: every mod's data load has run by now, ENB Lights For Effect Shaders' among them
		Plugin::DropGroundLights();
		Plugin::DropBurningBanners();
		Plugin::DropBodyLights();
		Plugin::DropSheathedGlow();
		Plugin::DropHeldLights();
		Plugin::DropRows();
		Plugin::DropWaitingLoads();
		HandMerge::Drop();
		Plugin::HoldNativeShadowForLoad();
		Fade::OnGameLoading();
	}

	// with Illuminated installed too, RELight does not run and its message tells the player to remove one: the two light the same spells
	std::atomic<bool> gBothLightingMods{ false };

	[[nodiscard]] bool IlluminatedModLoaded() { return GetModuleHandleA("Illuminated.dll") != nullptr; }

	void Handle(SKSE::MessagingInterface::Message* a_msg)
	{
		if (a_msg->type == SKSE::MessagingInterface::kPostLoad && IlluminatedModLoaded()) {
			gBothLightingMods = true;
			SKSE::log::critical("Illuminated - Spell Lighting NG is installed too: RELight - Spell Lighting NG does not run this session");
		}
		if (gBothLightingMods) {
			if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
				RE::DebugMessageBox("RELight - Spell Lighting NG and Illuminated - Spell Lighting NG are both installed, so RELight does not run. Remove one of them.");
			}
			return;
		}
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kPostLoad:
			EngineFixesCheck::Judge("RELight - Spell Lighting NG");
			Fade::OnPluginLoad();       // the fading module: logs whether powerofthree's Tweaks (required) keeps the editor IDs
			Plugin::OfferToDevBench();  // inspect kind=relight and relight.control, when DevBench is loaded (optional)
			Fade::OnPostLoad();
			// after every plugin has loaded: the hook written last runs first, and ours must run before RE::Light's
			Plugin::InstallSpellLightHooks();
			// Dynamic Wards 2.0 changes a ward's casting art from its menu; its hand light follows. Only when it is loaded:
			// SKSE refuses a listener for a plugin that is not, and CommonLib logs that as an error players report (2.1)
			if (Plugin::WardsSteppedDown()) {
				SKSE::GetMessagingInterface()->RegisterListener("DynamicWards", [](SKSE::MessagingInterface::Message* a_m) {
					// handled on the main thread, whichever thread Dynamic Wards sends from
					LightKit::Guarded("Dynamic Wards note", [a_m]() {
						if (auto* tasks = a_m && a_m->type == 'DWAC' ? SKSE::GetTaskInterface() : nullptr) {
							tasks->AddTask([]() {
								LightKit::Guarded("Dynamic Wards message", []() {
									Plugin::RefindHandLights();
									Plugin::ForgetBodyArt();  // the casting art the body lights leave out moved too
								});
							});
						}
					});
				});
			}
			break;
		case SKSE::MessagingInterface::kDataLoaded:
			// on VR too, as Illuminated: the graph sink's slot is the same there (CommonLib's TESObjectREFR.h base order)
			ShieldWardWatch::Install();  // ahead of the load work: a stop there does not cost it
			OnDataLoaded();
			break;
		case SKSE::MessagingInterface::kPreLoadGame:
			ForgetOldGame();
			LightKit::Cost::Reset();  // the worst times start again with each game
			break;
		case SKSE::MessagingInterface::kPostLoadGame:
		case SKSE::MessagingInterface::kNewGame:
			if (a_msg->type == SKSE::MessagingInterface::kNewGame) {
				ForgetOldGame();
			}
			// a save that did not load (SKSE passes its success as the data) leaves the old game: what kPreLoadGame let go comes back
			if (a_msg->type == SKSE::MessagingInterface::kPostLoadGame && !a_msg->data) {
				SKSE::log::warn("the save did not load: this game's lights are made again");
				Plugin::RenewAfterFailedLoad();
			}
			// a failed load keeps the game that was running, and its lights' registrations with it; a game that loaded forgets them first,
			// before any step below that could stop the rest
			if (a_msg->type == SKSE::MessagingInterface::kNewGame || a_msg->data) {
				Plugin::DropNativeShadow();
				Plugin::ForgetWeaponRegistrations();
			}
			// a save holds the Burn'em Banners global as it was when it was made: the menu's switch wins (Illuminated's ApplyGlobals)
			Plugin::SyncBurnEmGlobal();
			Plugin::ApplyWards("a save loaded");  // a ward mod that resets art at load may have put it back
			Plugin::RefindHandLights();           // Dynamic Wards 2.0's ranked hand art, set at data load in whichever order
			Plugin::WatchWeaponLights();          // a loaded game is a cell change of hers
			Plugin::NoteOptionsLook();
			Plugin::NoteSweep(Plugin::SweepWhy::kGameLoad);
			break;
		default:
			break;
		}
	}

	// an exception never leaves into the game from any message either (kDataLoaded's work has its own, more telling, guard)
	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (a_msg) {
			LightKit::Guarded("SKSE message", [a_msg]() { Handle(a_msg); });
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	// ONE trampoline for every call this DLL wraps, 14 bytes a 5-byte call: the spell-light sites (4 on AE, 3 on SE: the fourth
	// is AE's alone), the cell animations and Burn'em's burn start (trampoline check.py counts them). VR writes only the three
	// spell-light sites, so it asks for those alone
	const bool            vr = REL::Module::IsVR();
	const bool            ae = REL::Module::IsAE();
	constexpr std::size_t kSite = 14;
	SKSE::Init(a_skse, { .trampoline = true, .trampolineSize = vr ? 3 * kSite : ae ? 6 * kSite :
	                                                                                 5 * kSite });
	// the wrong game: loaded but idle - a false here makes SKSE add its own "exit game?" box over the guard's
	if (!RuntimeGuard::RightGame("RELight - Spell Lighting NG", "RELight - Spell Lighting NG", "RELight - Spell Lighting NG - VR")) {
		return true;
	}
	// the spell-light hooks are installed at SKSE's post-load (OnMessage), after every plugin has loaded
	// a refused listener means no moment ever comes: the log says so rather than the plugin idling without a word
	if (const auto* messaging = SKSE::GetMessagingInterface(); !messaging || !messaging->RegisterListener(OnMessage)) {
		try {
			SKSE::log::critical("SKSE's messages could not be listened to: no light is made this session");
		} catch (...) {
		}
	}
	SKSE::log::info("RELight - Spell Lighting NG {} loaded on Skyrim {} ({}); waiting for the game's data", SKSE::GetPluginVersion().string("."), REL::Module::get().version().string("."),
		REL::Module::IsVR() ? "VR build" : "SE / AE build");
	return true;
}
