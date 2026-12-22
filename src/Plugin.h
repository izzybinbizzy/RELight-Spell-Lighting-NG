// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
// GPL-3.0-or-later; see LICENSE and the notice at the top of main.cpp.
//
// What the files share. The file map is at the top of main.cpp.

#pragma once

#include "LightKit.h"

#include <shared_mutex>

#include <array>
#include <cstdint>

namespace Plugin
{
	// ------------------------------------------------------------------ Data.cpp: what the installed options light
	//
	// Every layer the installer put down (Core, and each ticked option) brings one small text file into
	// Data\SKSE\Plugins\RELightSpellLightingNG\. The build writes them; this reads them once, when the game has loaded its
	// data. They say which objects this mod lights (the sliders scale those and nothing else), which layers are
	// tick-box options (the menu draws a switch for each), the sprays and beams RE::Light lights (ours for the menu),
	// the hand lights, the held lights, and the color an art pick gives the objects it recolors.
	inline constexpr std::size_t kNone = static_cast<std::size_t>(-1);

	using LightKit::StringHash;  // LightMath.h: std::string keys looked up by std::string_view without a temporary string
	using LightKit::StringMap;

	using LightKit::Lower;     // LightMath.h: the one lower-casing helper
	using LightKit::Relaxed;   // a value one thread writes and another reads (LightKit.h)
	using LightKit::SameText;  // and the one case-blind compare

	// the mod's own values in the advanced settings file (Fade::Tuning; registered in main.cpp)
	inline std::atomic<float> gNearby{ 2800.0f };          // [Lights] NearbyDistance: Hand lights for - Everyone nearby
	inline std::atomic<float> gVaeEffects{ 4.0f };         // [Enchanted Weapons] VAERebornEffects: VAE Reborn's swirls, a share of its own
	inline std::atomic<float> gGroundLightsOn{ 1.0f };     // [Vanilla and ENB] GroundLights
	inline std::atomic<float> gGroundLightVRHand{ 0.0f };  // [Vanilla and ENB] GroundLightAtVRHand - VR only (Illuminated's)
	inline std::atomic<float> gVanillaSaturation{ 1.4f };  // [Vanilla and ENB] VanillaColorStrength - Vanilla and ENB (Illuminated's)
	inline std::atomic<float> gVanillaStrength{ 1.35f };   // [Vanilla and ENB] VanillaBrightness - Vanilla only (Illuminated's)

	struct Option
	{
		std::string download, name, id;  // id: "Spells - Runes", the settings file's key
		std::string category, author;    // a patch's place on the Patches page (`menugroup`); author empty: listed on its own
		std::string desc;                // what it lights, broadly (`desc`), shown when the mouse is over its switch
		bool        weapons{ false };    // it is a weapon option (`download`): the Weapon lights setting puts it out
		int         order{ 0 };          // a later layer overrides an earlier one
		int         menu{ 0 };           // where it sits in the menu, which is NOT the override order
		bool        switchable{ false };
		// its switch: flipped by the menu (render thread), read on the main thread (every frame, and for each 3D the loads noted)
		Relaxed<bool> on{ true };
		// its own strength slider on its Configs line, 25-200 % on top of Brightness (Settings.cpp OptionStrengthOf); the same threads
		Relaxed<int> strength{ 100 };
		std::size_t  meshes{ 0 }, bases{ 0 }, streams{ 0 };
		// counted every frame on the main thread, shown in the menu (render thread)
		Relaxed<std::size_t> lit{ 0 }, heldOut{ 0 };
	};

	struct Stream
	{
		std::string  key, node;  // node "-": the light sits at the projectile's own origin
		RE::NiColor  color{ 1.0f, 1.0f, 1.0f };
		float        fade{ 1.0f }, radius{ 133.0f }, size{ 2.5f }, cutoff{ 0.3f };
		RE::NiPoint3 at;  // where the light sits on the mesh (a held light; a stream's is not read - RE::Light lights it)
		// a held light keyed by its form: the full model path key `at` was measured on - a weapon wearing another model gets none
		std::string model;
		int         order{ 0 };
		std::size_t option{ kNone };
	};

	// one hand light, as one layer lights it: the layer's own light for the casting-art mesh `key`
	struct Hand
	{
		std::string  key;
		RE::NiColor  color{ 1.0f, 1.0f, 1.0f };
		std::uint8_t rgb[3]{ 255, 255, 255 };
		float        fade{ 1.0f }, radius{ 133.0f }, size{ 2.0f }, cutoff{ 0.2215f };
		bool         inverseSquare{ true }, portalStrict{ true };
		int          order{ 0 };
		std::size_t  option{ kNone };
		int          pickGroup{ -1 }, pickChoice{ -1 };  // an art pick's line: it counts while that pick is chosen
	};

	// a hand light's Dynamic Lighting: a Pulse (breathe) or a Flicker (crackle), run on our hand light (Brightness.cpp)
	struct HandFx
	{
		bool  flicker{ false };
		float perSecond{ 0.0f }, intensity{ 0.0f };
		int   order{ 0 };
	};

	// RE::Light marks every light that moves with its owner (torches, spell lights) `fadeAmount = 4`: its flicker prevention
	// (IsLightAffectingSurface, disableLights.cpp) lets such a light reach every surface instead of only the surfaces whose
	// seven closest lights it was among when they were first counted. Our hand and held lights never pass through
	// RE::Light, so they carry the mark themselves - without it they lit only actors with flicker prevention on (a user's
	// report: "some magic doesn't work in 1st person")
	inline constexpr float kMovingLightMark = 4.0f;

	// RE::Light's marks on a light it made: its name starts "RL" (a config's light, LightManager.cpp), and an enchantment
	// light also carries fadeAmount 5 (ShaderReferenceEffect::Init; its sheathe handler reads the same two)
	[[nodiscard]] inline bool IsReLightLight(const RE::NiLight* a_light) noexcept
	{
		const char* n = a_light ? a_light->name.c_str() : nullptr;
		return n && n[0] == 'R' && n[1] == 'L';
	}
	[[nodiscard]] inline bool IsEnchantLight(const RE::NiLight* a_light) noexcept
	{
		return IsReLightLight(a_light) && a_light->fadeAmount == 5.0f;
	}

	// the build's cutoff: K * fade / (reach² + size²), clamped where Community Shaders reads one (LightKit.h)
	using LightKit::CutoffFor;
	using LightKit::kK;

	// ------------------------------------------------------------------ Hooks.cpp (out of main.cpp since 2.2, as Illuminated's main.cpp)
	void InstallSpellLightHooks();  // SKSE's post-load, every plugin loaded: the spell-light call sites (ours before RE::Light's)
	void InstallLateHooks();        // data load: the 3D loads, the player update, effect updates and cell animations
	void DropWaitingLoads();        // a game loads, or a new one starts: the made lights and 3D loads waiting for a store are the old game's

	// ------------------------------------------------------------------ Lighting.cpp (Illuminated's, the same tests)
	// found, never picked, as Illuminated finds it - which lighting the game draws with,
	// read once at data load: Community Shaders (its inverse square shader, Light Limit Fix's built-in one, or
	// CommunityShaders.dll loaded - 2.2), else an ENB that is running or its settings in the game folder (2.2: never over
	// Community Shaders), else Vanilla. Only where a light cannot work without it: the hand lights (drawn plain off Community
	// Shaders), their ground light (GroundLights.cpp), the held and stream lights. RE::Light stays the main driver of the rest.
	enum class Lighting : int
	{
		kShaders = 0,
		kEnb = 1,
		kVanilla = 2
	};
	void                      ReadLighting();  // data load, after the settings, before the hand lights
	[[nodiscard]] Lighting    LightingFound();
	[[nodiscard]] const char* LightingName(Lighting a_lighting);
	// the lights are written in Community Shaders' inverse square words (a flag and the cutoff in two words of a light - LightKit.h
	// has how); off it they are drawn plain (LightKit::PlainOf) and those words are ambient color
	[[nodiscard]] bool        InverseSquare();
	[[nodiscard]] bool        LightLimitFix();            // CommunityShaders.dll is loaded: a light of ours carries Light Limit Fix's words, inverse square or not
	bool                      ReadShadowSystemAgain();    // after a loading screen, on the main thread: true when the shader mod's local shadows were switched off
	[[nodiscard]] bool        ShadowSystemSwitchedOff();  // a menu closed, on the main thread: the same, once the shader mod's settings were saved
	[[nodiscard]] bool        ShadowSystem();             // Open Shaders, or Bottled Shaders with Local Light Shadows on: a shadow light of ours past the game's four slots stays lit
	[[nodiscard]] std::string LightingReport();           // the same as JSON, for DevBench
	// his 384 (Illuminated's look): on Vanilla every light of ours a third brighter under the slider and its color stronger
	[[nodiscard]] float       VanillaStrength();
	[[nodiscard]] RE::NiColor VanillaLook(RE::NiColor a_color);
	namespace Isl = LightKit::Isl;

	// GroundLights.cpp: a twin of each hand's casting light that lights the ground, off Community Shaders (Illuminated's)
	void                      TickGroundLights();
	void                      DropGroundLights();   // a game loads, or a new one starts: the twins and the hands they follow are the old game's
	void                      RenewGroundLights();  // a loading screen ended: every twin let go, the next visit hangs a new one
	[[nodiscard]] std::size_t GroundLightCount();
	[[nodiscard]] std::size_t GroundLightsMade();
	[[nodiscard]] std::size_t GroundLightsLeftHidden();  // GroundLights.cpp: casting lights the game holds hidden on a caster whose hands are down
	// Hooks.cpp: projectile / explosion / hazard 3D loads so far, 4 each: synchronous off / on the main thread, background off / on it
	[[nodiscard]] std::array<std::uint32_t, 12> MagicLoadWays();
	// Hooks.cpp: a spell light the mod keeps dark now (a switched-off option, a hand light held out) - its twin too
	[[nodiscard]] bool WantedDark(RE::NiLight* a_light);
	// Hooks.cpp: a caster's light "Hand lights for - Everyone nearby" keeps out while the caster is far (main thread)
	[[nodiscard]] bool KeptOutByBudget(RE::NiLight* a_light);

	void                                                LoadData();
	[[nodiscard]] std::vector<Option>&                  Options();
	[[nodiscard]] const std::vector<std::size_t>&       OptionsInMenuOrder();  // by `menu`, never the alphabetical file order
	[[nodiscard]] std::size_t                           DataFiles();
	[[nodiscard]] std::size_t                           OptionOf(const RE::TESForm* a_base);                  // kNone when this mod does not light it
	[[nodiscard]] std::size_t                           OptionOfShader(const RE::TESEffectShader* a_shader);  // an enchantment's, by editor ID
	[[nodiscard]] bool                                  OptionLit(std::size_t a_option);                      // its switch is on, and Weapon lights if it is a weapon's
	[[nodiscard]] bool                                  CreatureProjectile(const RE::TESForm* a_base);        // Creatures' alone: no row or raised light of ours
	[[nodiscard]] const Stream*                         StreamOf(const RE::TESForm* a_base);                  // nullptr unless it is one of our streams
	[[nodiscard]] std::optional<RE::NiColor>            TintOf(const RE::TESForm* a_base);                    // an art pick's color, by value
	[[nodiscard]] const RE::NiColor*                    HandColorOf(const RE::TESForm* a_base);               // game art: its element's hand color
	[[nodiscard]] std::string                           MeshKey(std::string_view a_path);
	[[nodiscard]] std::string                           PathKey(std::string_view a_path);
	[[nodiscard]] const StringMap<std::vector<Hand>>&   Hands();                           // hand key -> the layers that light it, highest order first
	[[nodiscard]] const std::unordered_set<RE::FormID>& SprayLightRecords();               // spray light records, lit through our configs
	[[nodiscard]] const std::unordered_set<RE::FormID>& BeamLightRecords();                // beam light records (2.3: raised copies, Streams.cpp)
	[[nodiscard]] std::optional<RE::Color>              RecordColor(RE::FormID a_record);  // his color for a spray / beam record, if the data names one
	[[nodiscard]] const HandFx*                         HandFxOf(std::string_view a_key);  // nullptr: this hand does not breathe
	// nullptr unless we light this weapon in the hand or this shield on the arm: its form first, then (a weapon in first person)
	// its first-person model, then its model - a shield's world model, then each of its addons' worn models
	[[nodiscard]] const Stream* HeldOf(const RE::TESBoundObject* a_item, bool a_firstPerson);
	// nullptr unless a `body` line lights this art model on an actor (BodyLights.cpp): its full path key, then its bare name
	[[nodiscard]] const Stream* BodyOf(const RE::BGSArtObject* a_art);
	// nullptr unless a `body` line names this effect shader by its form ("0xID~Plugin" - Frozen Electrocuted Combustion's bodies)
	[[nodiscard]] const Stream*                     BodyOf(const RE::TESEffectShader* a_shader);
	[[nodiscard]] std::vector<RE::TESEffectShader*> BodyShaders();  // every effect shader a body line lights (after data load)
	// nullptr unless a `cloud` line lights this cone: one light held where its cloud is (Rows.cpp), matched exactly, as `body`
	[[nodiscard]] const Stream* CloudOf(const RE::BGSProjectile* a_projectile);

	// ------------------------------------------------------------------ Keep.cpp: the one place a game light is held
	using GoneLights = std::unordered_set<const RE::NiLight*>;
	void                      KeepLight(RE::NiLight* a_light);  // any thread: alive for our lists while the game has it
	void                      SweepKeptLights();                // main thread, first each frame: what left the game is forgotten, then freed
	[[nodiscard]] std::size_t KeptLights();
	struct KeptLight
	{
		std::string   name;
		std::uint32_t refs{ 0 };
		std::string   parent;
		std::string   root;
		bool          culled{ false };
		// its entries in the scene node's lists: active, shadow, queued to add, queued to remove, the unnamed one
		int active{ 0 };
		int shadow{ 0 };
		int queuedAdd{ 0 };
		int queuedRemove{ 0 };
		int unnamed{ 0 };
	};
	// main thread (devbench report): what Keep.cpp holds, its first a_most
	[[nodiscard]] std::vector<KeptLight> KeptLightList(std::size_t a_most);
	void                                 ForgetSpellLights(const GoneLights& a_gone);   // Hooks.cpp (it calls Options.cpp's too)
	void                                 ForgetOptionLights(const GoneLights& a_gone);  // Options.cpp: called by ForgetSpellLights only
	void                                 ForgetHandLights(const GoneLights& a_gone);    // HandLights.cpp
	void                                 ForgetSliderLights(const GoneLights& a_gone);  // Brightness.cpp

	// ------------------------------------------------------------------ HandLights.cpp: lights on the caster's hands
	// what a hand light's dress wrote: Brightness's bases for it, so a pass that scaled it first is never baked in
	struct Dressed
	{
		float fade{ -1.0f };  // -1: no light, nothing known
		float radius{ -1.0f };
		float cutoff{ -1.0f };  // -1: not an inverse-square light
	};
	void                      MakeHandLights();                               // once, after the data and the settings are read
	void                      RefindHandLights();                             // when a save loads: casting art may have changed
	void                      ApplyHandLights(bool a_log);                    // after any switch that decides who lights a hand
	[[nodiscard]] const Hand* HandOfLight(const RE::TESObjectLIGH* a_light);  // nullptr unless it is one of ours, in use
	// a record of ours that no hand wears any more (a menu change between the cast's read of it and its light): the record the
	// caster's effect has now, null when it has none or is not found; nothing for a record that was never a hand's (HandLights.cpp). a_left: the
	// hand the light is made at, nothing when its node names none
	[[nodiscard]] std::optional<RE::TESObjectLIGH*> RecordAfterSwitch(const RE::TESObjectLIGH* a_light, RE::TESObjectREFR* a_caster, std::optional<bool> a_left);
	Dressed                                         DressHandLight(RE::NiLight* a_light, const Hand& a_hand);                     // -> what it wrote (fade -1: no light)
	void                                            NoteHandLight(RE::NiLight* a_light, const std::string& a_key, int a_nature);  // a lit hand light, so a menu change reaches it (main thread)
	[[nodiscard]] std::size_t                       HandOptionOf(const std::string& a_key);                                       // the option whose layer lights that hand now (kNone: none)
	[[nodiscard]] int                               NatureOfHand(const RE::Actor* a_actor, bool a_left);                          // the kind of the spell in that hand (NatureKind.h index), -1 for none
	[[nodiscard]] bool                              HandLightHeldOut(const RE::NiLight* a_light);                                 // put out by a switch until the next cast
	[[nodiscard]] std::size_t                       HandLightsMade();
	[[nodiscard]] std::size_t                       HandEffects();
	[[nodiscard]] std::size_t                       AutoHandEffects();  // spells lit by an automatic hand light now

	// ------------------------------------------------------------------ Settings.cpp: the settings file
	void                      LoadSettings(bool a_log = true);  // a_log false: the quiet early read before the data (main.cpp)
	[[nodiscard]] bool        SettingsUnread() noexcept;        // the settings file is there and was not read whole: nothing saved this session
	[[nodiscard]] bool        SettingsDamaged() noexcept;       // held unread only for a few letters that are not UTF-8: its values are used
	void                      SaveSettings();
	[[nodiscard]] int         BrightnessPercent();
	void                      SetBrightnessPercent(int a_percent);
	[[nodiscard]] float       Brightness();
	[[nodiscard]] int         ReachPercent();
	void                      SetReachPercent(int a_percent);
	[[nodiscard]] float       Reach();
	[[nodiscard]] std::size_t GlowLimit();          // the most body glows on others lit at once, fixed per lighting (Settings.cpp)
	[[nodiscard]] bool        FecFrozenFadesOut();  // a body FEC froze: its glow fades a few seconds in (BodyLights.cpp)
	void                      SetFecFrozenFadesOut(bool a_on);
	[[nodiscard]] bool        FecBurningFadesOut();  // a body FEC burned: its glow fades once its flames die down
	void                      SetFecBurningFadesOut(bool a_on);
	[[nodiscard]] bool        HandLightsOn();
	void                      SetHandLightsOn(bool a_on);
	[[nodiscard]] bool        ThrallSheathedOn();  // the Flame Thrall keeps its hand glow while put away (SheathedGlow.cpp)
	void                      SetThrallSheathedOn(bool a_on);
	[[nodiscard]] bool        StrangeRunesLightOn();  // the Strange Runes switch (Settings.cpp)
	void                      SetStrangeRunesLightOn(bool a_on);
	[[nodiscard]] bool        StrangeRunesLoaded();   // StrangeRunes.esp's hand runes were found at data load
	[[nodiscard]] bool        StrangeRunesHands();    // the switch on and Strange Runes loaded: its runes light the casting hands
	[[nodiscard]] bool        HandAndStaffShadows();  // her hand and staff lights cast a shadow (Hooks.cpp PlaceHerShadow)
	void                      SetHandAndStaffShadows(bool a_on);
	[[nodiscard]] bool        HandShadowsAnchored();  // Anchored: one steady shadow from between her hands (Illuminated's same setting)
	void                      SetHandShadowsAnchored(bool a_on);
	// the Shadows page's Spells ticks, one per kind of spell light (Settings.cpp, HandMerge.h's kind bits)
	enum class SpellShadow : int
	{
		kStreams,
		kExplosions,
		kGround,
		kGlows,
		kEnchanted
	};
	[[nodiscard]] bool                       SpellShadowOn(SpellShadow a_kind);
	void                                     SetSpellShadowOn(SpellShadow a_kind, bool a_on);
	[[nodiscard]] std::uint32_t              SpellShadowKinds();    // the ticked kinds' bits, for HandMerge::Carry
	[[nodiscard]] int                        VaerEffectsPercent();  // VAE Reborn's swirls, percent of its own (gVaeEffects x100)
	void                                     SetVaerEffectsPercent(int a_percent);
	[[nodiscard]] bool                       BurnEmBannersLoaded();        // BurnEmBanners.esp is loaded
	[[nodiscard]] bool                       BurnEmBannersLightsItself();  // its switch on: Burn'em Banners' own banner light, not ours
	void                                     SetBurnEmBannersLightsItself(bool a_on);
	void                                     MakeBurnEmGlobal();                                           // data load: RELightBurnEmBannersLight, made in memory (Burn'em's Light Placer file waits on it)
	void                                     SyncBurnEmGlobal();                                           // main thread: the global at the switch's value
	void                                     WatchBurningBanners();                                        // data load: a burning banner's fire light (BurningBanners.cpp)
	void                                     WatchRadiantBow();                                            // data load: our Radiant Bow lights follow its color picks (RadiantBowColors.cpp)
	[[nodiscard]] std::uint32_t              RadiantBowGeneration();                                       // moves on with each read of its picks
	[[nodiscard]] std::optional<RE::NiColor> RadiantBowSkyColor(std::string_view a_model, bool a_hazard);  // its Sky impact pick on our light, or none
	[[nodiscard]] bool                       RadiantBowSkyModel(std::string_view a_model, bool a_hazard);  // one of the two Sky models our rows light
	void                                     TickBurningBanners();                                         // the player update: the banners the game said started or stopped burning (main thread)
	void                                     RetuneBurningBanners();                                       // a setting changed: the burning banners' lights under the new values (main thread)
	void                                     DropBurningBanners();                                         // a load or a loading screen: every banner light let go (main thread)
	// the five nature switches (Settings.cpp, NatureKind.h): index 0 frost ... 4 plants; -1 = no kind, always on
	[[nodiscard]] bool        NatureLightsOn(int a_index);
	void                      SetNatureLightsOn(int a_index, bool a_on);
	[[nodiscard]] bool        AnyNatureOff();
	[[nodiscard]] int         NatureIndexOf(const RE::TESForm* a_form);  // the kind of a form's model, -1 for none
	[[nodiscard]] bool        NatureKindOff(std::string_view a_path);    // a model of a kind whose switch is off
	[[nodiscard]] bool        EnbShaderLightsOn();                       // the ENB Lights For Effect Shaders switch (Settings.cpp)
	void                      SetEnbShaderLightsOn(bool a_on);
	[[nodiscard]] bool        EnbShaderLightsLoaded();                   // its DLL is loaded
	[[nodiscard]] bool        EnbShadersGivenBack();                     // its switch on and it loaded: its lights glow on FEC's bodies, ours stand down
	[[nodiscard]] bool        EnbShaderActor(const RE::Actor* a_actor);  // an actor its own ini lets it light
	void                      ApplyEnbShaderLights();                    // its light on our shaders: back with its switch on, else off (main thread)
	void                      TakeEnbShaderLights();                     // once, before a game loads: the body shaders we light that it lit
	void                      FindStrangeRunes();                        // data load, before the hand lights (HandLights.cpp)
	[[nodiscard]] std::size_t VibrantOption();                           // the Vibrant Weapons EAE option, kNone while it is not installed (HandLights.cpp)
	[[nodiscard]] bool        VibrantOursLit();                          // our Vibrant Weapons EAE option installed and lit (HandLights.cpp)
	[[nodiscard]] bool        WeaponLightsOn();
	void                      SetWeaponLightsOn(bool a_on);
	[[nodiscard]] bool        EnchantedWeaponsOn();
	void                      SetEnchantedWeaponsOn(bool a_on);
	// a strength per kind of light beside the two main sliders, 25 to 200 % (his "All four"), each beside its kind's switch
	enum class Strength
	{
		kNone,
		kExplosions,
		// the rows along streams, sprays and bolts, and a spray's or bolt's own light
		kStreams,
		// glows on people: cloaks, flesh spells, FEC's bodies
		kGlows,
		// enchanted weapons' lights, as the Enchanted weapons switch counts them
		kEnchanted,
		// spells left on the ground: a hazard's light (Brightness.cpp StrengthOfBase)
		kGround,
	};
	[[nodiscard]] int   StrengthPercent(Strength a_kind);
	void                SetStrengthPercent(Strength a_kind, int a_percent);
	[[nodiscard]] float StrengthOf(Strength a_kind);  // 1 for kNone
	// the kind whose strength a Configs switch carries on its line (Explosions, Projectile Lights, Cloaks); kNone: its own slider
	[[nodiscard]] Strength KindOfSwitch(std::string_view a_option);
	// an option's own strength slider (every Configs switch but the kinds'): 25-200 %, the same for every file of its pack
	[[nodiscard]] int   OptionStrengthPercent(std::size_t a_option);
	void                SetOptionStrengthPercent(std::size_t a_option, int a_percent);
	[[nodiscard]] float OptionStrengthOf(std::size_t a_option);  // 1 for kNone and for a kind's switch
	[[nodiscard]] int   WardColor();                             // 0 vanilla blue, 1 white (Wards.cpp)
	void                SetWardColor(int a_color);
	void                SetOptionOn(std::size_t a_index, bool a_on);
	// Illuminated's settings, ported (his "add everything from illuminated into relight ... sister mods"). The lighting is
	// never a pick here: it is found by itself (LightingFound, Lighting.cpp), as his later word asked
	[[nodiscard]] int  HandLightsFor();  // 0 everyone, 1 everyone nearby, 2 player and followers, 3 player only
	void               SetHandLightsFor(int a_v);
	[[nodiscard]] bool AutoLightsOn();
	void               SetAutoLightsOn(bool a_on);
	[[nodiscard]] bool AllLightsOff();  // Performance: every light of this mod off - the options' lights, hand, held and ground lights
	void               SetAllLightsOff(bool a_off);
	[[nodiscard]] int  ArtPick(int a_group);  // the art pick of a DataText::kPickGroups group; 0 = the game's own
	void               SetArtPick(int a_group, int a_v);
	[[nodiscard]] bool PickActive(int a_group, int a_choice);  // a line of art pick a_choice counts now (a_group -1: no pick's)
	// Data.cpp: an art pick changed in the menu - its colors reach the next lookup, and the lights already lit re-read them
	void                        ArtPickChanged();
	[[nodiscard]] std::uint32_t TintEpoch();  // moves on with each pick change
	void                        SetDynamicLighting(bool a_on);
	[[nodiscard]] bool          DynamicLighting();             // the saved choice (the menu): the RE::Light lights flicker as their configs say
	[[nodiscard]] bool          DynamicLightingThisSession();  // the choice this session's data was read with - it applies at the next start
	void                        FixDynamicLighting();          // main.cpp, before the data: the session takes the saved choice
	[[nodiscard]] bool          PulseShapes();                 // Dynamic Lighting's third choice, Cinematic (Off / Regular / Cinematic)
	void                        SetPulseShapes(bool a_on);
	[[nodiscard]] bool          PulseRealistic();   // Realistic this session: hand lights and rows pulse in their kind's shape (Pulse.h)
	[[nodiscard]] bool          PerformanceMode();  // the Performance page's Quality pick on Performance (his 2026-10-20 order)
	void                        SetPerformanceMode(bool a_on);
	// every setting and switch as (key, value), and back - the menu's presets (Menu.cpp)
	[[nodiscard]] std::vector<std::pair<std::string, int>> SettingsSnapshot();
	void                                                   ApplySettingsSnapshot(const std::vector<std::pair<std::string, int>>& a_values);

	// Hooks.cpp: "Hand lights for" (the light budget for big fights) leaves this actor out - no hand light, no held light
	[[nodiscard]] bool LeftOutByBudget(const RE::Actor* a_actor);
	void               ReadyOldHands();  // the player update: hands readied before a light switch moved (HandLights.cpp, HandRedress.h)

	// ------------------------------------------------------------------ Options.cpp: the switches
	// the lights one 3D's cull found, held until AdoptOptionLights takes them into the list
	using LightList = std::vector<RE::NiPointer<RE::NiLight>>;
	void UpdateOptionLights();  // every frame (main thread)
	// on a 3D the loads noted (main thread, Hooks.cpp TakeMagicLoads): a switched-off option's lights under it are put out at
	// once and returned, with that option in a_option, for AdoptOptionLights to take into the list
	[[nodiscard]] LightList          CullOptionLightsUnder(RE::NiAVObject* a_root, std::size_t& a_option);
	void                             AdoptOptionLights(std::size_t a_option, const LightList& a_lights);  // main thread
	[[nodiscard]] bool               HeldOutForOption(const RE::NiLight* a_light);                        // main thread
	[[nodiscard]] RE::TESObjectREFR* ReferenceOf(RE::NiAVObject* a_obj);                                  // the reference a scene-graph object belongs to
	// a hazard's or explosion's 3D after its Load3D (main thread), and its end: a plain NiNode root carries no reference, so ReferenceOf asks this pair
	void                      NotePlainRoot(const RE::NiAVObject* a_root, const RE::TESObjectREFR* a_ref);
	void                      ForgetPlainRoots(const RE::TESObjectREFR* a_ref);
	[[nodiscard]] std::size_t EnchantOptionOf(const RE::NiLight* a_light);    // kNone unless it is an enchantment light of ours
	[[nodiscard]] Strength    EnchantStrengthOf(const RE::NiLight* a_light);  // its strength's kind this frame (main thread)
	// a flesh spell's light this frame where FleshFX's look wins on its shader: the hue it is drawn in (LightKit.h FleshFx),
	// else nullptr: the dim light in the skin's own color (main thread)
	[[nodiscard]] const RE::NiColor* FleshHueOf(const RE::NiLight* a_light);

	// ------------------------------------------------------------------ Brightness.cpp: our own sliders
	void UpdateBrightness(float a_delta);  // every frame, before the fading module; a_delta is the game's frame time
	// the fading module (Fade*.cpp) wrote this light's fade: taken only when it started from our value (never scaled twice)
	void NoteFadeWrite(const RE::NiPointLight* a_light, float a_before, float a_after);
	// the fading module wrote this light's reach (radius x and y): the same handshake as the fade, so the Reach slider and
	// the fading's "reach follows" never take each other's write for a new base and compound (the audit, 2026-10-14)
	void NoteReachWrite(const RE::NiPointLight* a_light, float a_before, float a_after);
	// the fading module moved this light's inverse-square cutoff ("Reach follows" on Community Shaders): the same handshake
	void NoteCutoffWrite(const RE::NiPointLight* a_light, float a_before, float a_after);
	// the fading module cooled this light's color, or an item's choice (Choose Your Own Color) went on or off it: the same handshake
	void NoteColorWrite(const RE::NiPointLight* a_light, const RE::NiColor& a_before, const RE::NiColor& a_after);
	// a_hand: a hand light this plugin made (never one of RE::Light's flickering lights); a_dressed: what its dress wrote
	// (DressHandLight), its Brightness bases - fade -1: none known, its values when this pass next meets it
	// a_option: the option whose own strength slider a hand light answers to (kNone: none)
	void RememberLight(RE::NiLight* a_light, const HandFx* a_fx = nullptr, Pulse::Kind a_kind = Pulse::Kind::kNone, bool a_hand = false,
		Dressed a_dressed = {}, std::size_t a_option = kNone);

	// ------------------------------------------------------------------ Streams.cpp: sprays, beams, breath shouts
	void RaiseStreamLights();    // once, after the data is read and the lighting found, BEFORE MakeHandLights
	void RecolorStreamLights();  // main thread: the sprays' and bolts' copies in the hand color of the art pick chosen now
	// a light record of ours (a spray's / bolt's plain copy, a beam record's other users' plain copy): made by the game's own
	// function, never RE::Light's (Hooks.cpp), and dressed by DressStreamLight - any thread
	[[nodiscard]] bool        IsOurLight(const RE::TESObjectLIGH* a_light);
	void                      DressStreamLight(RE::NiLight* a_light, const RE::TESObjectLIGH* a_record);
	[[nodiscard]] std::size_t RaisedLights();  // raised copies made
	[[nodiscard]] std::size_t PlainLights();   // plain copies made for the beam records' other users
	[[nodiscard]] bool        IsSprayLight(const RE::TESObjectLIGH* a_light);
	// the light RE::Light (or the game) makes for a projectile a `stream` line names: ours for the sliders
	[[nodiscard]] bool IsStreamObject(const RE::TESObjectREFR* a_ref);
	// main thread: the staff that fired a projectile, read once when its light or row is first met and kept, so a staff swapped while it
	// flies never recolors it (0: none)
	[[nodiscard]] RE::FormID FiredStaff(const RE::TESObjectREFR* a_ref);
	// main thread: Choose Your Own Color for a flying projectile - its spell's choice, else the choice of a_staff, the staff kept from
	// FiredStaff (black when off, none on Auto)
	[[nodiscard]] std::optional<RE::NiColor> FiredChoice(const RE::TESObjectREFR* a_ref, RE::FormID a_staff);

	// ------------------------------------------------------------------ Rows.cpp: a row of small lights along a bolt / spray / cone
	struct RowRecipe
	{
		RE::NiColor              color{ 1.0f, 1.0f, 1.0f };
		float                    fade{ 1.0f }, reach{ 300.0f };  // the projectile's own light: the row's middle glows as it would right under it
		bool                     beam{ true };                   // a bolt (along its model) - else a flame spray or cone (along its aim)
		std::size_t              option{ kNone };                // its switch
		bool                     cloud{ false };                 // a cone's cloud: one light on its path, held where the cloud is after the cone ends
		const RE::TESObjectLIGH* copy{ nullptr };                // the plain copy the projectile wears: a row with no tint follows its color now
	};
	void                      SetRowRecipes(std::unordered_map<RE::FormID, RowRecipe>&& a_recipes);  // once, data load (Streams.cpp)
	void                      QueueRow(RE::TESObjectREFR* a_ref);                                    // main thread: a projectile's 3D loaded - its row is hung next frame
	void                      UpdateRows();                                                          // every frame, main thread (the player update)
	void                      DropRows();                                                            // a game loads: the projectiles they hang on are the old game's
	[[nodiscard]] bool        IsRowLight(const RE::NiLight* a_light);                                // one of Rows.cpp's lights (any pass that walks the scene skips it)
	[[nodiscard]] std::size_t LiveRowLights();
	[[nodiscard]] std::size_t RowsMade();

	// ------------------------------------------------------------------ Held.cpp: a weapon's own light while it is drawn
	void                      UpdateHeldLights();  // every frame, after UpdateOptionLights
	void                      DropHeldLights();    // a game loads, or a new one starts: the old game's weapons
	void                      RenewHeldLights();   // a loading screen ended: every light taken off, the list of drawn actors kept
	[[nodiscard]] std::size_t LiveHeldLights();
	void                      NoteDrawing(RE::FormID a_actor);  // a weapon draw began or ended (any thread; Events.cpp)
	void                      WatchWeaponLights();              // her cell changed, she drew or equipped: her weapon lights checked a while (any thread)
	void                      ForgetWeaponRegistrations();      // a game loaded: no light of the last one is known by its address (main thread)
	void                      NoteHerEquip(RE::FormID a_base);  // she equipped or unequipped something (any thread; judged on the main thread)
	void                      WatchEvents();                    // at data load: the event sinks (Events.cpp)
	void                      TakeBodyNotes();                  // main thread, once a frame: a body came or went on a loader thread (Events.cpp)
	void                      RenewAfterFailedLoad();           // a save that did not load: the lights kPreLoadGame let go made again
	enum class SweepWhy : std::uint8_t
	{
		kDraw,
		kCell,
		kEquip,
		kDeath,
		kCamera,
		kNiNode,
		kActor3D,
		kMagicObject,
		kMagicDrop,
		kArtInit,
		kArtDetach,
		kRefLoad,
		kRefDrop,
		kGameLoad,
		kActor3DOut,
		kCount,
	};
	inline constexpr std::array<const char*, static_cast<std::size_t>(SweepWhy::kCount)> kSweepWhyNames{ "draw", "cell", "equip", "death", "camera", "ni node update",
		"actor 3d", "magic object", "magic object drop", "art init", "art detach", "reference load", "reference drop", "game load", "actor 3d out" };
	[[nodiscard]] std::uint32_t                                                          SweepNotes(std::size_t a_why) noexcept;  // how many times each kind of moment was heard: devbench's instrument
	void                                                                                 NoteSweep(SweepWhy a_why) noexcept;      // any thread: something that can end or bring a light happened (Keep.cpp)
	[[nodiscard]] bool                                                                   SweepWindowOpen() noexcept;              // the few frames after such a moment
	[[nodiscard]] bool                                                                   BudgetByDistance();                      // Hand lights for: Everyone nearby, which no event announces (Hooks.cpp)
	[[nodiscard]] std::vector<std::string>                                               SliderWalkLights();                      // main thread: for DevBench, the lights in the scene the sliders' walk calls ours
	void                                                                                 NoteSliderLook() noexcept;               // any thread: the sliders' walk looks for a few frames (Brightness.cpp)
	[[nodiscard]] const std::vector<RE::FormID>&                                         DrawnActorIds();                         // main thread: the actors with their hands out (Held.cpp)
	void                                                                                 NoteActorLoaded() noexcept;              // any thread: an actor's 3D came in, it may arrive with its weapon out (Held.cpp)
	// the optional Bottled Shaders shadow download is installed (its marker file): Candlelight's body light casts a shadow
	[[nodiscard]] bool ShadowPatch();
	// on Community Shaders its own shadow system casts her shadows from lights of ours added as shadow lights (no carrier of ours for
	// them there): true there while Hand and staff shadows is on and the mod's lights are
	[[nodiscard]] bool HerShadowsByShaders();
	// the same hand record with the omni shadow flag, for her own casts on Community Shaders; a_light itself when it has none
	[[nodiscard]] RE::TESObjectLIGH* ShadowTwinOf(RE::TESObjectLIGH* a_light);
	// a hand record in use whose twin could not be made: her hands keep the carrier on Community Shaders
	[[nodiscard]] bool ShadowTwinsMissing();
	// the hand records and their twins are written under this held alone (ApplyHandLights); the cast hook holds it shared while it reads
	// one and the game makes its light, so no cast reads a record half written. Taken before the hand lights' own lock, never inside it
	[[nodiscard]] std::shared_mutex& RecordsWriting();
	// RE::Light's own three kinds on Community Shaders (NativeShadows.cpp): the one of a ticked kind that lights her
	// most is added again as a shadow light; main thread, each player update. a_kindOf: HandMerge's kind of a light
	void               PlaceNativeShadow(bool a_on, std::uint32_t a_kinds, std::uint32_t (*a_kindOf)(RE::NiPointLight*));
	void               HoldNativeShadowForLoad();                               // a save is loading: a light off the scene waits for its outcome
	void               RestoreNativeShadow();                                   // the save did not load: that light goes back
	void               DropNativeShadow();                                      // a game loaded: nothing given back
	void               NoteLoadingScreen(bool a_opened) noexcept;               // a loading screen ended (any thread): forgotten next update
	[[nodiscard]] bool NativeShadowPending() noexcept;                          // a light is held as a native shadow, or on its way to or from one
	[[nodiscard]] bool NativeShadowHolds(const RE::NiLight* a_light) noexcept;  // the light is cast natively now, or on its way
	// one light of our own made and registered the ReLight way (main thread; nullptr when it could not be) - held and body lights
	[[nodiscard]] RE::BSLight* MakeOwnLight(const Stream& a_s, float a_fade, float a_reach, RE::NiNode* a_parent,
		RE::ShadowSceneNode* a_scene, const char* a_name, RE::NiPointLight*& a_made, bool a_shadow = false);
	// the sliders onto such a light (fade and reach as the caller worked them out)
	void RetuneOwnLight(RE::NiPointLight* a_light, const Stream& a_s, float a_fade, float a_reach, bool a_reachMoved);
	// what a held or body light's file fade and radius are multiplied by: Brightness, Reach, and off Community
	// Shaders the plain drawing (fade x 1.14, reach x 178 / 133)
	struct OwnScale
	{
		float fade, reach;
	};
	[[nodiscard]] OwnScale OwnLightScale();

	// ------------------------------------------------------------------ BodyLights.cpp: the body glow while casting
	void                        UpdateBodyLights();    // every frame, after UpdateHeldLights
	void                        RenewBodyLights();     // a loading screen ended: every body light let go, made again
	void                        DropBodyLights();      // a game loads, or a new one starts: the art they hang on is the old game's
	void                        ForgetBodyArt();       // casting art changed (Dynamic Wards' ranked hand art): its list is learned again
	void                        NoteArtStarted();      // an art started somewhere (any thread): the body lights look for new art
	void                        NoteBodyComing();      // an actor's load is noted (any thread): the game stores its body a moment later
	void                        NoteOptionsLook();     // something the option lights depend on happened (any thread): their walk runs
	void                        BumpSettings();        // a setting or switch changed (Settings.cpp)
	[[nodiscard]] std::uint32_t SettingsGeneration();  // bumped by every setting / switch change: a pass waiting on events looks again
	[[nodiscard]] std::size_t   LiveBodyLights();
	[[nodiscard]] std::size_t   BodyLightsMade();

	// ------------------------------------------------------------------ SheathedGlow.cpp: the Flame Thrall's glow while put away
	void NoteSheathedGlow() noexcept;  // any thread: her hands, an equip, the camera or a setting changed - the pass looks until they settle
	void WatchHerHands();              // at data load: her own draw / sheathe slot (not on VR)
	void TickSheathedGlow();           // every frame after UpdateBodyLights; returns at once unless noted
	void DropSheathedGlow();           // a game loads or a loading screen ends: the light let go, made again by the next pass

	// ------------------------------------------------------------------ Wards.cpp: one ward, one dome, and its color
	void                                     ApplyWards(const char* a_why);  // one dome per ward and the color pick; nothing while Dynamic Wards is loaded
	[[nodiscard]] bool                       WardsSteppedDown();             // Dynamic Wards is loaded: the wards are its
	[[nodiscard]] bool                       StrangeWardsHandShows();        // Strange Wards installed and 360 Ward not: the game's ward hand shows
	[[nodiscard]] std::optional<RE::NiColor> Other360Color();                // 360 Ward - Other colors' sphere color; none = its own orange
	[[nodiscard]] std::optional<RE::NiColor> StrangeWardsPick();             // its Amber / Sswaye Special color; none = its Blue pick

	// ------------------------------------------------------------------ VaerSwirls.cpp: VAER Reborn's swirl on Thaumaturgy's effects
	void VaerSwirls();  // once, after the data is read: Thaumaturgy's nine effect copies wear VAER's swirl art and shader

	// ------------------------------------------------------------------ Menu.cpp
	void        RegisterMenu();
	void        RegisterMenuTail();           // after the fading module's pages: Performance (the testing DLL's Diagnostics last)
	std::string ShowTestPage(int a_page);     // devbench only, never saved: a menu page in a window of its own (-1 closes)
	bool        ShowTestPopup(int a_button);  // devbench only: open the Settings popup of the n-th switch on the test page, once

	// ------------------------------------------------------------------ DevBench.cpp: the settings and what was made, for a test bench
	void OfferToDevBench();  // SKSE's post-load: inspect kind=relight and relight.control, when DevBench is loaded (optional)
}
