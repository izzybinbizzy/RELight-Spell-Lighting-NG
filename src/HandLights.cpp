// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
// GPL-3.0-or-later; see LICENSE and the notice at the top of main.cpp.
//
// The light on the caster's hands - no plugin, no script.
//
// Casting art hangs off the actor, so no RE::Light mesh config reaches it. Instead each magic effect whose casting
// art is a mesh this mod lights is pointed, in memory, at its casting light: a light record made here in the color,
// strength and reach the installed layers give that mesh. RE::Light switches off casting lights it has no config for,
// and an in-memory record can have none, so main.cpp's hook makes these lights itself and never hands them on.
// Nothing is saved; take the mod out and every effect keeps its own light.
//
// AUTOMATIC HAND LIGHTS (Illuminated's, ported - his "add everything from illuminated into relight"): a spell
// whose casting art no layer lights (another mod's spell this mod has no patch for) would be dark - RE::Light switches its
// casting light off, having no config for it. Behind the setting "Light spells this mod has no patch for" it gets a hand
// light of ours instead, at the middle strength and reach of the tuned hand lights. Its color, in Illuminated's order:
// its own casting light's, else the light of the projectile it fires,
// else its art's (LightKit.h ArtColor), else the color most of the tuned spells of its resistance group wear (every group).
// A spell with none of them keeps what it has: no color is guessed.

#include "Fade.h"
#include "CreatureSpells.h"
#include "EffectElements.h"
#include "HandMerge.h"
#include "HandRedress.h"
#include "NatureKind.h"
#include "Plugin.h"
#include "StrangeRunes.h"
#include "VibrantLights.h"

#include <unordered_set>

namespace Plugin
{
	namespace
	{
		struct Target
		{
			RE::EffectSetting* effect{ nullptr };
			RE::TESObjectLIGH* own{ nullptr };  // the light its plugin gave it
			std::string        key;
			bool               automatic{ false };  // no layer lights its art: key names an automatic hand (gAutoHands)
		};

		constexpr std::string_view                kAutoPrefix = "auto ";
		constexpr std::array<std::string_view, 5> kSkipPrefixes{ "trap", "hazard", "voice", "ench", "test" };  // Illuminated's pass 1 list

		constexpr std::uint32_t kLighInverseSquare = LightKit::kRecordInverseSquare;  // on a LIGH record (LightKit.h)

		// a hand light already lit: a menu change reaches it at once instead of on the next cast
		struct Live
		{
			RE::NiLight* light{ nullptr };  // held in Keep.cpp; ForgetHandLights drops it here before it is freed
			std::string  key;
			bool         heldOut{ false };  // put out because nothing lights its key any more
			int          nature{ -1 };      // the nature kind of the spell it was made for (NatureKind.h index), -1 for none
		};

		std::mutex                                                gLock;
		std::vector<Target>                                       gTargets;
		std::vector<Live>                                         gLive;
		std::unordered_map<std::string, RE::TESObjectLIGH*>       gCopies;
		std::unordered_map<const RE::TESObjectLIGH*, const Hand*> gInUse;
		std::size_t                                               gLit = 0, gAutoLit = 0;
		std::map<std::string, Hand, std::less<>>                  gAutoHands;   // "auto r,g,b" -> its hand (stable: a map's nodes never move)
		std::unordered_map<std::string, RE::TESObjectLIGH*>       gAutoCopies;  // the same key -> its light record
		// each hand record in use -> its shadow twin (the same values with the omni shadow flag), made on the main thread in
		// ApplyHandLights and read by the light hook under gLock: the game adds a light made from a record with a shadow flag as a
		// shadow light (GenDynamic, Signatures 17610 +0x4AB)
		std::unordered_map<const RE::TESObjectLIGH*, RE::TESObjectLIGH*> gShadowTwins;
		bool                                                             gTwinsMissing{ false };  // a record in use has no twin (under gLock)

		[[nodiscard]] bool AutoKey(std::string_view a_key) { return a_key.starts_with(kAutoPrefix); }

		[[nodiscard]] bool SkippedPrefix(const RE::EffectSetting* a_effect)
		{
			// the fading module keeps every magic effect's editor ID (the game drops them), so no other plugin is needed
			std::string low = Lower(Fade::EditorID(a_effect));
			if (low.size() > 4 && low.starts_with("dlc")) {
				low = low.substr(4);
			}
			return std::ranges::any_of(kSkipPrefixes, [&](std::string_view p) { return low.starts_with(p); });
		}

		// the first layer of the art pick chosen now (every layer that is no pick's counts), or nullptr
		const Hand* FirstOfPick(const std::vector<Hand>& a_layers)
		{
			const auto it = std::ranges::find_if(a_layers, [](const Hand& a_h) { return PickActive(a_h.pickGroup, a_h.pickChoice); });
			return it != a_layers.end() ? &*it : nullptr;
		}

		// the layer that lights this hand now: the highest order whose option is not switched off, of the art pick chosen now -
		// else, for a hand only another pick lit when the game started, that pick's light until the next start
		const Hand* Winner(const std::string& a_key)
		{
			const auto& hands = Hands();
			auto        it = hands.find(a_key);
			if (it == hands.end()) {
				return nullptr;
			}
			const Hand* other = nullptr;
			for (const auto& h : it->second) {
				if (!OptionLit(h.option)) {
					continue;
				}
				if (PickActive(h.pickGroup, h.pickChoice)) {
					return &h;
				}
				other = other ? other : &h;
			}
			return other;
		}

		// a copy of a hand in another color, made once per hand (under gLock, like every caller)
		const Hand* Tinted(std::unordered_map<const Hand*, Hand>& a_copies, const Hand* a_hand, const RE::NiColor& a_color)
		{
			auto [it, fresh] = a_copies.try_emplace(a_hand, *a_hand);
			if (fresh) {
				const auto byte = [](float a_v) { return static_cast<std::uint8_t>(std::lround(std::clamp(a_v, 0.0f, 1.0f) * 255.0f)); };
				it->second.color = a_color;
				it->second.rgb[0] = byte(a_color.red);
				it->second.rgb[1] = byte(a_color.green);
				it->second.rgb[2] = byte(a_color.blue);
			}
			return &it->second;
		}

		// the ward color pick: White gives the ward's hand light white, in the layer's own strength and reach - never while
		// Dynamic Wards colors the wards. Strange Wards' own hand (no 360 Ward) wears its pick's color whatever the White look
		// says; its Blue pick keeps the layer's blue
		const Hand* Picked(const Hand* a_hand)
		{
			if (!a_hand || MeshKey(a_hand->key) != "wardinhandfx") {
				return a_hand;
			}
			if (WardsSteppedDown()) {
				return nullptr;  // every ward is Dynamic Wards' when it loads: no hand light of ours beside its own
			}
			if (const auto other = Other360Color()) {
				static std::unordered_map<const Hand*, Hand> recolored;
				return Tinted(recolored, a_hand, *other);  // 360 Ward - Other colors: the hand light in the sphere's color
			}
			if (StrangeWardsHandShows()) {
				static std::unordered_map<const Hand*, Hand> strange;
				const auto                                   pick = StrangeWardsPick();
				return pick ? Tinted(strange, a_hand, *pick) : a_hand;
			}
			if (WardColor() != 1) {
				return a_hand;
			}
			static std::unordered_map<const Hand*, Hand> white;
			return Tinted(white, a_hand, { 1.0f, 1.0f, 1.0f });
		}

		// vanilla MagicLightFrostHand01's shape (falloff 1, field of view 90, near clip 1) with the layer's color, reach and strength
		// a_extra: flags the record carries beyond the hand's own (a shadow twin's omni shadow), written in the same store, so a cast on
		// another thread never reads the record without them
		void Fill(RE::TESObjectLIGH* a_light, const Hand& a_hand, std::uint32_t a_extra = 0)
		{
			auto& d = a_light->data;
			d.time = -1;
			d.radius = static_cast<std::uint32_t>(std::lround(std::clamp(a_hand.radius, 0.0f, 100000.0f)));
			d.color.red = a_hand.rgb[0];
			d.color.green = a_hand.rgb[1];
			d.color.blue = a_hand.rgb[2];
			d.color.alpha = 0;
			std::uint32_t flags = a_hand.portalStrict ? static_cast<std::uint32_t>(RE::TES_LIGHT_FLAGS::kPortalStrict) : 0u;
			if (a_hand.inverseSquare) {
				flags |= kLighInverseSquare | LightKit::kRecordLinear;
			}
			d.flags = static_cast<RE::TES_LIGHT_FLAGS>(flags | a_extra);
			d.fallofExponent = 1.0f;
			d.fov = 90.0f;
			d.nearDistance = 1.0f;
			d.flickerPeriodRecip = 1.0f;
			d.flickerIntensityAmplitude = 0.0f;
			d.flickerMovementAmplitude = 0.0f;
			a_light->fade = a_hand.fade;
		}
	}

	namespace
	{
		// Which magic effects wear a lit mesh. Found at data load and again when a save loads, because another plugin
		// (Dynamic Wards) can change casting art in memory too. An effect's own light is kept across a re-find. a_loadArt: an
		// art's color may be read off its model (LightKit::ArtColor) - only at data load: a re-find during play runs under
		// gLock, which the game threads' light hooks take, so it uses only the colors read then.
		// -> how many matched by full path
		std::size_t FindTargets(bool a_loadArt)
		{
			std::unordered_map<RE::EffectSetting*, RE::TESObjectLIGH*> own;
			for (auto& t : gTargets) {
				own.emplace(t.effect, t.own);
			}
			std::unordered_set<const RE::TESObjectLIGH*> ours;
			for (auto* c : gCopies | std::views::values) {
				ours.insert(c);
			}
			for (auto* c : gAutoCopies | std::views::values) {
				ours.insert(c);
			}
			gTargets.clear();
			std::size_t                     byPath = 0;
			std::vector<RE::EffectSetting*> uncovered;
			const auto                      ownOf = [&](RE::EffectSetting* a_effect) {
				RE::TESObjectLIGH* mine = a_effect->data.light;
				if (auto it = own.find(a_effect); it != own.end()) {
					mine = it->second;
				} else if (ours.contains(mine)) {
					mine = nullptr;
				}
				return mine;
			};
			for (auto* effect : LightKit::FormsOf<RE::EffectSetting>()) {
				if (!effect || !effect->data.castingArt) {
					continue;
				}
				const char* model = effect->data.castingArt->GetModel();
				if (!model || !*model) {
					continue;
				}
				// the full path first (a mod's own art under a shared file name), then the bare name
				auto key = PathKey(model);
				if (gCopies.contains(key)) {
					++byPath;
				} else {
					key = MeshKey(model);
				}
				if (!gCopies.contains(key)) {
					uncovered.push_back(effect);
					continue;
				}
				gTargets.push_back({ effect, ownOf(effect), std::move(key) });
			}
			// the automatic hand lights: the middle of the tuned hand lights (by fade x radius²), and each resistance group's
			// color as most of the tuned spells of that group wear it (every group - his ruling 2026-10-18; a spell no
			// resistance applies to is in none)
			std::vector<const Hand*> tuned;
			for (const auto& list : Hands() | std::views::values) {
				if (const auto* h = FirstOfPick(list)) {
					tuned.push_back(h);
				}
			}
			std::ranges::sort(tuned, {}, [](const Hand* h) { return h->fade * h->radius * h->radius; });
			std::map<RE::ActorValue, std::map<std::uint32_t, std::size_t>> byGroup;
			const auto                                                     pack = [](const std::uint8_t a_rgb[3]) { return (std::uint32_t{ a_rgb[0] } << 16) | (std::uint32_t{ a_rgb[1] } << 8) | a_rgb[2]; };
			const auto                                                     packColor = [](const RE::Color& c) { return (std::uint32_t{ c.red } << 16) | (std::uint32_t{ c.green } << 8) | c.blue; };
			// counted off the data's colors (each key's first layer that is no art pick's), not off the switches or the picks on
			// now: a menu switch or pick then changes no group's color, so nothing goes stale between re-finds (RELight #27, #52)
			const auto dataColor = [&](std::string_view a_key) -> std::optional<std::uint32_t> {
				const auto it = Hands().find(a_key);
				if (it == Hands().end() || it->second.empty()) {
					return std::nullopt;
				}
				const auto base = std::ranges::find_if(it->second, [](const Hand& a_h) { return a_h.pickGroup < 0; });
				return pack((base != it->second.end() ? *base : it->second.front()).rgb);
			};
			for (const auto& t : gTargets) {
				if (const auto group = t.effect->data.resistVariable; group != RE::ActorValue::kNone) {
					if (const auto color = dataColor(t.key)) {
						++byGroup[group][*color];
					}
				}
			}
			// Skyrim.esm's three fire lights stand for no one flame: a spell on one wears the fire hand's color (Illuminated's pass 0 too)
			const auto lightColor = [&](const RE::TESObjectLIGH* a_light) {
				const auto id = a_light->GetFormID();
				const bool fire = id == 0x0140EC || id == 0x01CBB3 || id == 0x10FBEC;
				return (fire ? dataColor("fireball01handeffects") : std::nullopt).value_or(packColor(a_light->data.color));
			};
			// a spell only creatures cast is Creatures' to light (the paired drop): it gets no automatic hand light here
			const auto& creatures = CreatureSpells::AtDataLoad().effects;
			std::size_t creature = 0;
			for (auto* effect : uncovered) {
				// a ward (its effect raises Ward Power) and any spell on a ward's hand art (named wardinhandfx - the game's, Dynamic
				// Wards' per rank, ours) are the wards' own: Dynamic Wards dresses every ward when it is installed, Wards.cpp when it
				// is not (Illuminated measured 32 ward effects on Dynamic Wards' uncolored art taking an orange / red light 2026-10-19)
				if (tuned.empty() || effect->data.castingType == RE::MagicSystem::CastingType::kConstantEffect ||
					effect->data.archetype == RE::EffectArchetypes::ArchetypeID::kLight || SkippedPrefix(effect) ||
					effect->data.primaryAV == RE::ActorValue::kWardPower || MeshKey(effect->data.castingArt->GetModel()).contains("wardinhandfx")) {
					continue;
				}
				if (creatures.contains(effect)) {
					if (a_loadArt) {
						SKSE::log::info("[HAND-CREATURE] {:08X} {} | only creatures cast it: left to Creatures", effect->GetFormID(), effect->GetFullName());
					}
					++creature;
					continue;
				}
				std::uint32_t rgb = 0;
				bool          found = true;
				const auto*   shot = effect->data.projectileBase ? effect->data.projectileBase->data.light : nullptr;
				const auto    group = effect->data.resistVariable != RE::ActorValue::kNone ? byGroup.find(effect->data.resistVariable) : byGroup.end();
				if (const auto* l = ownOf(effect)) {
					rgb = lightColor(l);
				} else if (shot) {
					rgb = lightColor(shot);
				} else if (const auto art = LightKit::ArtColor(effect->data.castingArt->GetModel(), a_loadArt)) {
					rgb = packColor(*art);
				} else if (group != byGroup.end() && !group->second.empty()) {
					rgb = std::ranges::max_element(group->second, {}, [](const auto& kv) { return kv.second; })->first;
				} else {
					found = false;
				}
				if (!found) {
					continue;  // no color to read: it keeps what it has
				}
				// a black light is an author's dark on purpose (Colorful Bound Weapons' black summon): black stays dark
				if (static_cast<int>((std::max)({ (rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF })) < LightKit::kDarkTop) {
					continue;
				}
				auto key = std::format("{}{},{},{}", kAutoPrefix, (rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
				if (!gAutoHands.contains(key)) {
					Hand h = *tuned[tuned.size() / 2];
					h.key = key;
					h.rgb[0] = static_cast<std::uint8_t>(rgb >> 16);
					h.rgb[1] = static_cast<std::uint8_t>(rgb >> 8);
					h.rgb[2] = static_cast<std::uint8_t>(rgb);
					h.color = { h.rgb[0] / 255.0f, h.rgb[1] / 255.0f, h.rgb[2] / 255.0f };
					h.option = kNone;
					auto* copy = LightKit::NewForm<RE::TESObjectLIGH>();
					if (!copy) {
						continue;
					}
					Fill(copy, h);
					gAutoCopies.emplace(key, copy);
					gAutoHands.emplace(key, std::move(h));
				}
				gTargets.push_back({ effect, ownOf(effect), std::move(key), true });
			}
			if (a_loadArt) {
				SKSE::log::info("automatic hand lights: {} spell(s) only creatures cast, left to Creatures", creature);
			}
			// an effect whose casting art moved to a mesh no layer lights is no target now: it gets its own light back,
			// or it would keep our light for the art it no longer wears
			for (const auto& [effect, light] : own) {
				if (ours.contains(effect->data.light) &&
					std::ranges::none_of(gTargets, [effect](const Target& a_t) { return a_t.effect == effect; })) {
					effect->data.light = light;
				}
			}
			return byPath;
		}

	}

	void RefindHandLights()
	{
		HandMerge::TakeBack();  // as ApplyHandLights: nothing written here is undone by the merge
		std::size_t n = 0, byPath = 0;
		bool        none = false;
		{
			std::lock_guard l{ gLock };
			none = gCopies.empty();
		}
		if (none) {
			// no hand light to find again, but a save holds Strange Runes' global as it was and a preset may move the other
			// switches ApplyHandLights answers to: they still win
			ApplyHandLights(false);
			return;
		}
		{
			// it gives an effect its own light back, and a cast reads an effect's light record: the records' lock first, as ApplyHandLights
			std::unique_lock writing{ RecordsWriting() };
			std::lock_guard  l{ gLock };
			byPath = FindTargets(false);
			n = gTargets.size();
		}
		SKSE::log::info("hand lights: re-found - {} magic effect(s) wear one of their meshes ({} by full path)", n, byPath);
		ApplyHandLights(true);
	}

	void MakeHandLights()
	{
		// the lighting was read just before (Lighting.cpp ReadLighting): off Community Shaders the hand lights are drawn plain
		// (DressHandLight) and light the ground through their twins (GroundLights.cpp)
		std::size_t made = 0, failed = 0, byPath = 0;
		{
			std::lock_guard l{ gLock };
			gCopies.clear();
			gTargets.clear();
			// a hand only another art pick lights gets no light this session (its pick switched to in the menu lights it from the
			// next start): its spells keep the automatic light they had
			for (const auto& [key, list] : Hands()) {
				const auto* first = FirstOfPick(list);
				if (!first) {
					continue;
				}
				auto* copy = LightKit::NewForm<RE::TESObjectLIGH>();
				if (!copy) {
					++failed;
					continue;
				}
				Fill(copy, *first);
				gCopies.emplace(key, copy);
				++made;
			}
			byPath = FindTargets(true);  // data load: no game thread runs a light hook yet
		}
		SKSE::log::info(
			"hand lights: {} light(s) made in memory, {} failed; {} magic effect(s) wear one of their meshes ({} by "
			"their full art path); inverse square lighting {}",
			made, failed, gTargets.size(), byPath, InverseSquare() ? "found" : "not found");
		{
			std::lock_guard l{ gLock };
			const auto      autos = std::ranges::count_if(gTargets, [](const Target& t) { return t.automatic; });
			SKSE::log::info("automatic hand lights: {} spell(s) no layer lights get one, in {} color(s); setting {}", autos, gAutoCopies.size(),
				AutoLightsOn() ? "on" : "off");
			for (const auto& t : gTargets) {
				if (t.automatic) {
					SKSE::log::info("[HAND-AUTO] {:08X} {} | {}", t.effect->GetFormID(), t.effect->GetFullName(), t.key);
				}
			}
		}
		ApplyHandLights(true);
	}

	std::size_t VibrantOption()
	{
		const auto& opts = Options();
		const auto  it = std::ranges::find(opts, "Weapons - Vibrant Weapons EAE", &std::remove_cvref_t<decltype(opts)>::value_type::id);
		return it == opts.end() ? kNone : static_cast<std::size_t>(it - opts.begin());
	}

	// our Vibrant Weapons EAE option is installed and lit (its switch, and Weapon lights): then the art is ours and theirs goes dark
	bool VibrantOursLit()
	{
		const auto option = VibrantOption();
		return option != kNone && OptionLit(option);
	}

	void FindStrangeRunes()
	{
		SKSE::log::info("Strange Runes: {} hand rune light(s) found", StrangeRunes::Find());
		SKSE::log::info("Vibrant Weapons EAE - Enchantment Lights: {} light record(s) found", VibrantLights::Find());
		SKSE::log::info("Vibrant Weapons EAE: {} art record(s) found", VibrantLights::FindArts());
	}

	void ApplyHandLights(bool a_log)
	{
		// a menu or preset change runs between two player updates: her merged hand lights get their own values and shown state back
		// first, so what this writes (a light switched off and hidden, a new color) is never undone by the merge (HandMerge.h)
		HandMerge::TakeBack();
		std::size_t lit = 0, given = 0;
		// the runes' own light: back with the Strange Runes switch on, or with every light of ours off
		StrangeRunes::Apply(StrangeRunesHands() || AllLightsOff(), StrangeRunesHands() && !AllLightsOff(), HandLightsOn() && !AllLightsOff());
		Fade::WakeHands();  // a rune on a hand now is the rune's, or ours again
		// Vibrant Weapons EAE - Enchantment Lights' own lights: dark while our Vibrant Weapons EAE option lights that art, back otherwise
		VibrantLights::Apply(!VibrantOursLit() || AllLightsOff());
		ApplyEnbShaderLights();  // ENB Lights For Effect Shaders' light on FEC's bodies: back with its switch on, or with all ours off
		{
			// first the records' write lock, then the hand lights' own: the cast hook takes them in that order too
			std::unique_lock writing{ RecordsWriting() };
			std::lock_guard  l{ gLock };
			gInUse.clear();
			const bool on = HandLightsOn() && !AllLightsOff();
			for (auto& [key, copy] : gCopies) {
				if (const Hand* h = on ? Picked(Winner(key)) : nullptr) {
					Fill(copy, *h);
					gInUse[copy] = h;
				}
			}
			const bool autoOn = on && AutoLightsOn();
			for (auto& [key, copy] : gAutoCopies) {
				if (autoOn) {
					gInUse[copy] = &gAutoHands.find(key)->second;
				}
			}
			// with the shader mod's own shadows every record in use gets its twin in the values it wears now (made once and kept, like its record);
			// elsewhere no cast reads a twin, so none is made. A twin that could not be made is counted: her hand keeps the carrier
			gTwinsMissing = false;
			if (ShadowSystem()) {
				for (const auto& [copy, hand] : gInUse) {
					auto& twin = gShadowTwins[copy];
					if (!twin) {
						twin = LightKit::NewForm<RE::TESObjectLIGH>();
					}
					if (twin) {
						Fill(twin, *hand, static_cast<std::uint32_t>(RE::TES_LIGHT_FLAGS::kOmniShadow));
					} else {
						gTwinsMissing = true;
					}
				}
			}
			std::size_t autoLit = 0;
			// the keys of spells of a nature kind switched off, and of the rest: a hand's light whose key only the first hold goes out now
			std::unordered_set<std::string> natureOffKeys, natureOnKeys;
			for (auto& t : gTargets) {
				const auto& copies = t.automatic ? gAutoCopies : gCopies;
				const auto  found = copies.find(t.key);
				auto*       copy = found != copies.end() ? found->second : nullptr;
				// a hand of a nature kind switched off gives the spell back its own light; the kind comes off the casting art, since an
				// automatic hand's key names only its color
				const auto* art = t.effect->data.castingArt;
				const char* artPath = art ? art->GetModel() : nullptr;
				const bool  natureOff = AnyNatureOff() && NatureKindOff(artPath ? std::string_view(artPath) : std::string_view(t.key));
				// a nature kind switched off is unlit: not its own light either
				auto* want = copy && gInUse.contains(copy) && !natureOff ? copy : (natureOff && !AllLightsOff() ? nullptr : t.own);
				(natureOff ? natureOffKeys : natureOnKeys).insert(t.key);
				if (t.effect->data.light != want) {
					t.effect->data.light = want;
				}
				if (copy && want == copy) {
					++lit;
					autoLit += t.automatic ? 1 : 0;
				} else {
					++given;
				}
			}
			gLit = lit;
			gAutoLit = autoLit;
			// the lights already in a caster's hands take the change now; one whose key nothing lights any more goes out
			// until the next cast gives the effect its own light back
			for (auto& live : gLive) {
				const auto  autoIt = AutoKey(live.key) ? gAutoHands.find(live.key) : gAutoHands.end();
				const Hand* h = autoIt != gAutoHands.end() ? (autoOn ? &autoIt->second : nullptr) : on ? Picked(Winner(live.key)) :
				                                                                                         nullptr;
				if (h && natureOffKeys.contains(live.key) && !natureOnKeys.contains(live.key)) {
					h = nullptr;  // a nature kind switched off: its light in the hand goes out now, not at the next cast
				}
				// its own spell's kind switched off, even when another kind's spell shares its key (an automatic light's color key)
				if (h && live.nature >= 0 && AnyNatureOff() && !NatureLightsOn(live.nature)) {
					h = nullptr;
				}
				if (h) {
					if (live.heldOut) {
						if (!KeptOutByBudget(live.light)) {
							LightKit::ShowAgain(live.light);  // a far caster's stays out (Hooks.cpp)
						}
						live.heldOut = false;
					}
					const auto dressed = DressHandLight(live.light, *h);
					RememberLight(live.light, HandFxOf(h->key), Pulse::Kind::kNone, true, dressed, h->option);
				} else if (!live.heldOut) {
					live.light->SetAppCulled(true);
					live.heldOut = true;
				}
			}
		}
		if (a_log) {
			SKSE::log::info("hand lights: {} magic effect(s) lit by this mod, {} left with their own light", lit, given);
		}
		HandRedress::Note();  // a spell already out keeps the light it was readied with, or none: it is readied again
		NoteSheathedGlow();   // the Flame Thrall's light while put away follows the same switches
	}

	// the player update, only after ApplyHandLights asked: a hand whose light is not the one a cast readied now would give it is readied
	// again (HandRedress.h)
	void ReadyOldHands()
	{
		HandRedress::Tick([](RE::Actor& a_actor, const RE::ActorMagicCaster& a_caster, const RE::TESObjectLIGH& a_record) {
			const auto*     light = a_caster.light ? a_caster.light->light.get() : nullptr;
			const bool      none = LeftOutByBudget(&a_actor) && !BudgetByDistance();  // "Hand lights for" gives this caster none at all
			std::lock_guard l{ gLock };
			const bool      ours = light && std::ranges::any_of(gLive, [light](const Live& a_l) { return a_l.light == light; });
			// the game's own record gives RE::Light's light or none at all, so a hand without ours is right as it is
			return ours != (!none && gInUse.contains(&a_record));
		});
	}

	bool ShadowPatch()
	{
		static const bool on = [] {
			std::error_code ec;
			return std::filesystem::exists("Data/SKSE/Plugins/RELightSpellLightingNG/Bottled Shaders Shadows.ini", ec);
		}();
		return on;
	}

	std::shared_mutex& RecordsWriting()
	{
		static std::shared_mutex writing;
		return writing;
	}

	RE::TESObjectLIGH* ShadowTwinOf(RE::TESObjectLIGH* a_light)
	{
		std::lock_guard l{ gLock };
		const auto      it = a_light ? gShadowTwins.find(a_light) : gShadowTwins.end();
		return it != gShadowTwins.end() && it->second ? it->second : a_light;
	}

	bool HerShadowsByShaders() { return ShadowSystem() && HandAndStaffShadows() && !AllLightsOff(); }

	bool ShadowTwinsMissing()
	{
		std::lock_guard l{ gLock };
		return gTwinsMissing;
	}

	std::optional<RE::TESObjectLIGH*> RecordAfterSwitch(const RE::TESObjectLIGH* a_light, RE::TESObjectREFR* a_caster, std::optional<bool> a_left)
	{
		auto*           actor = a_light && a_caster ? a_caster->As<RE::Actor>() : nullptr;
		std::lock_guard l{ gLock };
		const auto      keyIn = [a_light](const auto& a_copies) -> const std::string* {
			const auto it = std::ranges::find_if(a_copies, [a_light](const auto& a_kv) { return a_kv.second == a_light; });
			return it != a_copies.end() ? &it->first : nullptr;
		};
		const auto* handKey = a_light ? keyIn(gCopies) : nullptr;
		const auto* autoKey = a_light && !handKey ? keyIn(gAutoCopies) : nullptr;
		if (!handKey && !autoKey) {
			return std::nullopt;
		}
		const auto&              key = handKey ? *handKey : *autoKey;
		const RE::EffectSetting* found = nullptr;
		if (actor) {
			// read off the main thread where the game makes the light there: the answer is the record that very call goes on with, so it cannot
			// wait for a task. A caster lives as long as its actor and a spell is a form, never freed while the game runs; a spell changed
			// in that moment gives the old or the new record, both whole
			// the hand this light is made at before any other: two spells of one key may each have a light of their own
			const auto&       casters = actor->GetActorRuntimeData().magicCasters;
			const std::size_t own = !a_left ? std::size(casters) : (*a_left ? RE::Actor::SlotTypes::kLeftHand : RE::Actor::SlotTypes::kRightHand);
			for (std::size_t i = 0; i < std::size(casters); ++i) {
				const auto* spell = casters[i] ? casters[i]->currentSpell : nullptr;
				if (!spell || (found && i != own)) {
					continue;
				}
				for (const auto* effect : spell->effects) {
					const auto* base = effect ? effect->baseEffect : nullptr;
					if (base && std::ranges::any_of(gTargets, [&](const Target& a_t) { return a_t.effect == base && a_t.automatic == !handKey && a_t.key == key; })) {
						found = base;
						break;
					}
				}
			}
		}
		return found ? found->data.light : nullptr;
	}

	const Hand* HandOfLight(const RE::TESObjectLIGH* a_light)
	{
		if (!a_light) {
			return nullptr;
		}
		std::lock_guard l{ gLock };
		auto            it = gInUse.find(a_light);
		return it == gInUse.end() ? nullptr : it->second;
	}

	// dressed as RE::Light dresses a plugin light: fade, reach with the size in z, color, and under Community Shaders
	// the inverse square flag and cutoff. Returns what it wrote: Brightness's bases for the light
	Dressed DressHandLight(RE::NiLight* a_light, const Hand& a_hand)
	{
		if (!a_light) {
			return {};
		}
		const auto turn = LightKit::Turn();
		a_light->fadeAmount = kMovingLightMark;
		auto& data = a_light->GetLightRuntimeData();
		data.diffuse = a_hand.color;
		if (InverseSquare()) {
			data.fade = a_hand.fade;
			data.radius = { a_hand.radius, a_hand.radius, a_hand.size };
			if (a_hand.inverseSquare) {
				Isl::SetOn(a_light);
			}
			Isl::SetCutoff(a_light, a_hand.cutoff);
			return { data.fade, data.radius.x, Isl::On(a_light) ? Isl::Cutoff(a_light) : -1.0f };
		}
		// ENB and Vanilla: the layer's light is made for
		// inverse square lighting, which the game's own lighting does not draw - so it is drawn plain, as Illuminated draws
		// its lights there (LightKit::PlainOf), with an ambient of a tenth of its color (RE::Light's rule, Truman)
		const auto plain = a_hand.inverseSquare ? LightKit::PlainOf(a_hand.fade, a_hand.radius, a_hand.cutoff, a_hand.size) :
		                                          LightKit::Plain{ a_hand.fade, a_hand.radius };
		data.fade = plain.fade;
		data.radius = { plain.radius, plain.radius, a_hand.size };
		if (auto* point = netimmerse_cast<RE::NiPointLight*>(a_light)) {
			point->SetLightAttenuation(plain.radius);
		}
		// after the attenuation's words; a Community Shaders that draws linear reads them as its flags: Initialised alone
		if (LightLimitFix()) {
			Isl::SetOwnLinear(a_light);
		} else {
			data.ambient = LightKit::Tenth(VanillaLook(a_hand.color));
		}
		return { data.fade, data.radius.x };
	}

	// the nature kind of the spell in an actor's hand: its first effect whose casting art names one (main thread)
	int NatureOfHand(const RE::Actor* a_actor, bool a_left)
	{
		auto* actor = const_cast<RE::Actor*>(a_actor);
		auto* spell = actor ? actor->GetActorRuntimeData().selectedSpells[a_left ? RE::Actor::SlotTypes::kLeftHand : RE::Actor::SlotTypes::kRightHand] : nullptr;
		if (!spell) {
			return -1;
		}
		for (const auto* effect : spell->effects) {
			const auto* art = effect && effect->baseEffect ? effect->baseEffect->data.castingArt : nullptr;
			const char* path = art ? art->GetModel() : nullptr;
			if (const int kind = path ? NatureKind::IndexOf(NatureKind::KindFor(path, EffectElements::Of(path))) : -1; kind >= 0) {
				return kind;
			}
		}
		return -1;
	}

	// main thread (main.cpp NoteMagicLight)
	std::size_t HandOptionOf(const std::string& a_key)
	{
		std::lock_guard l{ gLock };
		const Hand*     h = Picked(Winner(a_key));
		return h ? h->option : kNone;
	}

	void NoteHandLight(RE::NiLight* a_light, const std::string& a_key, int a_nature)
	{
		if (!a_light) {
			return;
		}
		KeepLight(a_light);
		std::lock_guard l{ gLock };
		gLive.push_back({ a_light, a_key, false, a_nature });
	}

	void ForgetHandLights(const GoneLights& a_gone)
	{
		std::lock_guard l{ gLock };
		std::erase_if(gLive, [&](const Live& a_l) { return a_gone.contains(a_l.light); });
	}

	bool HandLightHeldOut(const RE::NiLight* a_light)
	{
		std::lock_guard l{ gLock };
		return std::ranges::any_of(gLive, [a_light](const Live& a_l) { return a_l.heldOut && a_l.light == a_light; });
	}

	std::size_t HandLightsMade()
	{
		std::lock_guard l{ gLock };
		return gCopies.size();
	}

	std::size_t HandEffects()
	{
		std::lock_guard l{ gLock };
		return gLit;
	}

	std::size_t AutoHandEffects()
	{
		std::lock_guard l{ gLock };
		return gAutoLit;
	}

}
