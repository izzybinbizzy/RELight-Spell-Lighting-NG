// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
// GPL-3.0-or-later; see LICENSE and the notice at the top of main.cpp.
//
// Reads the data files the installer put down, once, when the game has loaded its data.
//
// A line is TAB-separated (the build writes them; `relightgen.py read_data_text` is the same reader in Python and the
// build refuses a file it cannot read):
//   version 1 | file <download> <option> | order <n> | menu <n> | switch <0|1> | mesh <key> | base <0xID~Plugin>
//   stream <key> <node> <r> <g> <b> <fade> <radius> <size> <cutoff> <x> <y> <z>
//   hand <key> <r> <g> <b> <fade> <radius> <size> <cutoff> <inverse square 0|1> <portal strict 0|1>
//   spraylight <0xID~Plugin> [<r> <g> <b>]   a light record a spray makes; each spray wears a plain copy of it
//                              (Streams.cpp); the color only where his eye set one, else the record's own
//   beamlight <0xID~Plugin> [<r> <g> <b>]    the same for a beam our data lights (the bolts)
//   handfx <key> <pulse|flicker> <per second> <intensity>   a hand light's Dynamic Lighting (installed with it)
//   menugroup <category> <author or ->   where a patch sits on the Patches page
//   desc <text>   what the option lights, broadly - the menu shows it over the option's switch
//   download <Spells|Weapons>   the download the file came in (a file with no line: its `file` download)
//   tint <key or 0xID~Plugin> <r> <g> <b>   an art pick's color for the lights on an object (highest order wins)
//   held <key or 0xID~Plugin> <r> <g> <b> <fade> <radius> <size> <cutoff> <x> <y> <z> [<model>]   a weapon's own light while
//        it is drawn (Held.cpp); a key is matched exactly against the weapon's model (its full path key, then its bare name), or
//        its first-person model in first person; a form may name the model path key its point was measured on, and lights the
//        weapon only while it wears that model
//   body <key> <r> <g> <b> <fade> <radius> <size> <cutoff> <x> <y> <z>   the light for that art model when the game hangs
//        it on an actor (a cloak, a heal - BodyLights.cpp; never a spell's casting art); matched exactly, as `held` is
//   cloud <key> <r> <g> <b> <fade> <radius> <size> <cutoff> <x> <y> <z>   a cone whose one light stays where its cloud is
//        (Rows.cpp), in place of RE::Light's, which rides the cone away; matched exactly, as `body` is
//
// Objects are matched as RE::Light matches them: a form first, then the bare mesh key ("Magic\RuneFire01.nif" is
// "runefire01"), exactly, then the longest of our keys the object's key contains.

#include "DataText.h"
#include "Fade.h"
#include "FadeFormText.h"
#include "CreatureBases.h"
#include "CreatureSpells.h"
#include "Plugin.h"
#include "Po3Tweaks.h"

namespace Plugin
{
	namespace
	{
		namespace fs = std::filesystem;
		constexpr std::string_view kFolder = "Data/SKSE/Plugins/RELightSpellLightingNG";
		// Dynamic Wards 2.x wrote its ward-hand data file into this mod's folder under the old name (RelightSpellAddon); 3.x
		// writes none. Read that one file there for players still on 2.x, never anything else of the old folder
		constexpr std::string_view kOldDynamicWards = "Data/SKSE/Plugins/RelightSpellAddon/Dynamic Wards.txt";

		struct Tint
		{
			RE::NiColor color;
			int         order{ 0 };
			int         pickGroup{ -1 }, pickChoice{ -1 };  // an art pick's line: it counts while that pick is chosen
		};

		std::vector<Option>                         gOptions;
		std::vector<std::size_t>                    gMenuOrder;  // gOptions by `menu`, made once with the data (main thread)
		StringMap<std::size_t>                      gMeshOwner;  // key -> option (highest order wins)
		std::unordered_map<RE::FormID, std::size_t> gBaseOwner;  // form -> option
		StringMap<Stream>                           gStreams;    // key -> recipe (highest order wins)
		StringMap<Stream>                           gHeld;       // weapon mesh key -> its held light (highest order wins)
		std::unordered_map<RE::FormID, Stream>      gHeldBase;   // weapon form -> its held light (highest order wins)
		StringMap<Stream>                           gBody;       // art model key -> its body light (highest order wins)
		StringMap<Stream>                           gCloud;      // a cloud cone's model key -> its light (highest order wins)
		std::unordered_map<RE::FormID, Stream>      gBodyBase;   // an effect shader's form -> its body light
		// key -> EVERY layer's hand light, highest order first: a switched-off option hands the hand to the next layer
		StringMap<std::vector<Hand>>   gHands;
		std::unordered_set<RE::FormID> gSprayLights;
		std::unordered_set<RE::FormID> gBeamLights;  // a beam's own light record (Streams.cpp raises a copy of it)
		struct RecordTint
		{
			RE::Color color;
			int       order{ 0 };
		};
		// his color for a spray / beam record, where the data names one (highest order wins, as every other per-key line -
		// CodeRabbit on #18: the file read last decided it before)
		std::unordered_map<RE::FormID, RecordTint> gRecordColors;
		StringMap<HandFx>                          gHandFx;
		// key -> every layer's tint, highest order first: every art pick's is kept, the chosen one's counts (an art pick changed in
		// the menu recolors at once)
		StringMap<std::vector<Tint>>                      gMeshTints;
		std::unordered_map<RE::FormID, std::size_t>       gShaderOwner;  // effect shader -> option, by its editor ID (enchantments)
		std::unordered_map<RE::FormID, std::vector<Tint>> gBaseTints;
		std::atomic<std::uint32_t>                        gTintEpoch{ 0 };
		std::vector<std::string>                          gKeysLongestFirst, gStreamKeysLongestFirst, gTintKeysLongestFirst;
		std::size_t                                       gFiles = 0;

		// what a base form resolves to never changes after the data has loaded; Load3D asks from loader threads too
		std::mutex                                                                   gCacheLock;
		std::unordered_map<RE::FormID, std::size_t>                                  gOwnerCache;
		std::unordered_map<RE::FormID, const Stream*>                                gStreamCache;
		std::unordered_map<RE::FormID, std::pair<std::uint32_t, const RE::NiColor*>> gTintCache;  // with the art-pick epoch it was read in
		struct HeldAnswer
		{
			std::uintptr_t models{ 0 };  // the item's model paths it was answered for (ModelsOf)
			const Stream*  stream{ nullptr };
		};
		std::unordered_map<RE::FormID, HeldAnswer>    gHeldCache[2];  // [first person]: asked every frame per drawn weapon
		std::unordered_map<RE::FormID, const Stream*> gBodyCache;     // art object -> its body light: asked every frame per art

		// a bad data line never gives a negative or over-bright light
		[[nodiscard]] RE::NiColor ColorOf(float a_r, float a_g, float a_b)
		{
			const auto unit = [](float a_v) { return std::clamp(a_v, 0.0f, 255.0f) / 255.0f; };
			return { unit(a_r), unit(a_g), unit(a_b) };
		}

		[[nodiscard]] RE::FormID ResolveBase(std::string_view a_text)
		{
			// "0x1540E~Dawnguard.esm"
			const auto tilde = a_text.find('~');
			if (tilde == std::string_view::npos || tilde < 3) {
				return 0;
			}
			std::uint32_t local = 0;
			if (!FormText::ParseHex(a_text.substr(0, tilde), local)) {  // the whole text is the number (2.2's CodeRabbit round)
				return 0;
			}
			auto*       dh = RE::TESDataHandler::GetSingleton();
			const auto  plugin = a_text.substr(tilde + 1);
			const auto* file = dh ? dh->LookupModByName(plugin) : nullptr;
			// the plugin's own part of the id only: CommonLib adds the number to the plugin's index unmasked, so a load-order prefix
			// copied from xEdit would name another record (FormText::LocalID, as the fading module's readers do)
			// a number the plugin holds no record for resolves to 0, never to an id no form answers
			const auto id = file ? dh->LookupFormID(FormText::LocalID(local, Po3Tweaks::LoadedLight(file)), plugin) : 0;
			return id && RE::TESForm::LookupByID(id) ? id : 0;
		}

		template <class Map, class Value>
		void KeepHighest(Map& a_map, const typename Map::key_type& a_key, Value&& a_value, int a_order)
		{
			if (auto it = a_map.find(a_key); it == a_map.end() || it->second.order <= a_order) {
				a_map.insert_or_assign(a_key, std::forward<Value>(a_value));
			}
		}

		// the first layer that counts now, or nullptr
		template <class L>
		[[nodiscard]] const L* FirstActive(const std::vector<L>& a_layers)
		{
			const auto it = std::ranges::find_if(a_layers, [](const L& a_l) { return PickActive(a_l.pickGroup, a_l.pickChoice); });
			return it != a_layers.end() ? &*it : nullptr;
		}

		void AddTints(const DataText::File& a_file, int a_order, int a_group, int a_choice)
		{
			for (const auto& tint : a_file.tints) {
				const auto& key = tint.key;
				const Tint  t{ ColorOf(tint.rgb[0], tint.rgb[1], tint.rgb[2]), a_order, a_group, a_choice };
				if (const auto id = key.find('~') != std::string::npos ? ResolveBase(key) : 0) {
					gBaseTints[id].push_back(t);
				} else {
					gMeshTints[key].push_back(t);
				}
			}
		}

		void AddHands(const DataText::File& a_file, int a_order, std::size_t a_option, int a_group, int a_choice)
		{
			for (const auto& hand : a_file.hands) {
				const auto& v = hand.v;
				Hand        h;
				h.key = hand.key;
				for (std::size_t i = 0; i < 3; ++i) {
					h.rgb[i] = static_cast<std::uint8_t>(std::clamp(v[i], 0.0f, 255.0f));
				}
				h.color = ColorOf(v[0], v[1], v[2]);
				h.fade = v[3];
				h.radius = v[4];
				h.size = v[5];
				h.cutoff = v[6];
				h.inverseSquare = v[7] != 0.0f;
				h.portalStrict = v[8] != 0.0f;
				h.order = a_order;
				h.option = a_option;
				h.pickGroup = a_group;
				h.pickChoice = a_choice;
				gHands[h.key].push_back(std::move(h));
			}
		}

		// one file -> one option; false when it does not read, and nothing of it is kept. The text is read by DataText.h
		// (game-free, tested off the game); here its forms are resolved and its lights become the game's values
		[[nodiscard]] bool ReadFile(const fs::path& a_path)
		{
			std::ifstream in(a_path, std::ios::binary);
			if (!in) {
				return false;
			}
			const std::string text{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
			const auto        read = DataText::ReadText(text);
			if (read.badLine) {
				SKSE::log::warn("{} line {}: not a line this plugin reads", Fade::PathText(a_path.filename()), read.badLine);
			}
			if (!read.ok) {
				return false;
			}
			const auto& file = read.file;
			// an art pick's file counts only while that pick is chosen, a Dynamic Lighting file only while it is on (the installer's
			// questions until 2.6, menu settings since). Another pick's file still gives its colors, so a pick
			// changed in the menu recolors at once; the lights only that pick brings wait for the next start
			const int group = DataText::PickGroup(file.option.pickGroup);
			const int choice = group >= 0 ? DataText::PickChoice(group, file.option.pickName) : -1;
			if (group >= 0 && ArtPick(group) != choice) {
				if (!file.option.dynamic) {
					AddTints(file, file.option.order, group, choice);
					AddHands(file, file.option.order, kNone, group, choice);
				}
				return true;
			}
			if (file.option.dynamic && !DynamicLightingThisSession()) {
				return true;
			}
			Option opt;
			opt.download = file.option.download;
			opt.name = file.option.name;
			opt.id = file.option.id;
			opt.category = file.option.category;
			opt.author = file.option.author;
			opt.desc = file.option.desc;
			opt.order = file.option.order;
			opt.menu = file.option.menu;
			opt.switchable = file.option.switchable;
			opt.weapons = file.sawDownload ? file.option.weapons : opt.download == "Weapons";  // no `download` line: the heading was the download
			// a form key whose record is not loaded (its plugin missing, or a wrong id) is left out; the file names how many, once
			std::size_t unresolved = 0;
			std::string firstUnresolved;
			const auto  resolve = [&](std::string_view a_key) {
				const auto id = ResolveBase(a_key);
				if (!id && ++unresolved == 1) {
					firstUnresolved = a_key;
				}
				return id;
			};
			std::vector<RE::FormID> bases, sprays;
			for (const auto& b : file.bases) {
				if (const auto id = resolve(b)) {
					bases.push_back(id);
				}
			}
			for (const auto& s : file.sprays) {
				if (const auto id = resolve(s)) {
					sprays.push_back(id);
				}
			}
			const auto light = [](const DataText::LightText& a_text) {
				const auto& v = a_text.v;
				Stream      s;
				s.key = a_text.key;
				s.node = a_text.node;
				s.color = ColorOf(v[0], v[1], v[2]);
				s.fade = v[3];
				s.radius = v[4];
				s.size = v[5];
				s.cutoff = v[6];
				s.at = { v[7], v[8], v[9] };
				s.model = a_text.model;
				return s;
			};
			std::vector<Stream> streams, helds, bodies, clouds;
			for (const auto& s : file.streams) {
				streams.push_back(light(s));
			}
			for (const auto& s : file.helds) {
				helds.push_back(light(s));
			}
			for (const auto& s : file.bodies) {
				bodies.push_back(light(s));
			}
			for (const auto& s : file.clouds) {
				clouds.push_back(light(s));
			}
			const auto idx = gOptions.size();
			opt.meshes = file.meshes.size();
			opt.bases = bases.size();
			opt.streams = streams.size();
			gOptions.push_back(opt);
			const auto wins = [&](std::size_t a_current) { return gOptions[a_current].order <= opt.order; };
			const auto own = [&](auto& a_map, const auto& a_key) {
				if (auto it = a_map.find(a_key); it == a_map.end() || wins(it->second)) {
					a_map.insert_or_assign(a_key, idx);
				}
			};
			for (const auto& m : file.meshes) {
				own(gMeshOwner, m);
			}
			for (const auto id : bases) {
				own(gBaseOwner, id);
			}
			// a later layer takes a stream over (RE::Light lights it; the line only makes its object ours for the menu)
			for (auto& s : streams) {
				s.order = opt.order;
				s.option = idx;
				own(gMeshOwner, s.key);  // a stream's object is ours too, for the slider and the switch
				if (auto it = gStreams.find(s.key); it == gStreams.end() || it->second.order <= s.order) {
					gStreams.insert_or_assign(s.key, std::move(s));
				}
			}
			for (const auto id : sprays) {
				gSprayLights.insert(id);
			}
			for (const auto& b : file.beams) {
				if (const auto id = resolve(b)) {
					gBeamLights.insert(id);
				}
			}
			for (const auto& [form, c] : file.recordColors) {
				if (const auto id = resolve(form)) {
					const RecordTint tint{ RE::Color(static_cast<std::uint8_t>(c[0]), static_cast<std::uint8_t>(c[1]), static_cast<std::uint8_t>(c[2]), 0), opt.order };
					KeepHighest(gRecordColors, id, tint, opt.order);
				}
			}
			for (auto& s : helds) {
				s.order = opt.order;
				s.option = idx;
				const auto key = s.key;
				if (key.find('~') == std::string::npos) {
					KeepHighest(gHeld, key, std::move(s), opt.order);
				} else if (const auto id = resolve(key)) {
					KeepHighest(gHeldBase, id, std::move(s), opt.order);
				}
			}
			for (auto& s : bodies) {
				s.order = opt.order;
				s.option = idx;
				const auto key = s.key;
				if (key.find('~') == std::string::npos) {
					KeepHighest(gBody, key, std::move(s), opt.order);
				} else if (const auto id = resolve(key)) {
					KeepHighest(gBodyBase, id, std::move(s), opt.order);
				}
			}
			for (auto& s : clouds) {
				s.order = opt.order;
				s.option = idx;
				own(gMeshOwner, s.key);  // its cone is ours, for the switch
				const auto key = s.key;
				KeepHighest(gCloud, key, std::move(s), opt.order);
			}
			for (const auto& fx : file.fx) {
				KeepHighest(gHandFx, fx.key, HandFx{ fx.flicker, fx.perSecond, fx.intensity, opt.order }, opt.order);
			}
			if (unresolved) {
				SKSE::log::info("{}: {} form key(s) name no loaded record and were left out (the first: {})", Fade::PathText(a_path.filename()),
					unresolved, firstUnresolved);
			}
			AddTints(file, opt.order, group, choice);
			AddHands(file, opt.order, idx, group, choice);
			return true;
		}

		[[nodiscard]] std::string KeyOf(const RE::TESForm* a_base)
		{
			const auto* model = a_base ? a_base->As<RE::TESModel>() : nullptr;
			const char* path = model ? model->GetModel() : nullptr;
			return (path && *path) ? MeshKey(path) : std::string{};
		}

		[[nodiscard]] std::string PathKeyOf(const RE::TESForm* a_base)
		{
			const auto* model = a_base ? a_base->As<RE::TESModel>() : nullptr;
			const char* path = model ? model->GetModel() : nullptr;
			return (path && *path) ? PathKey(path) : std::string{};
		}

		// RE::Light's rule: the exact key, else the longest of ours the object's key contains
		template <class Map>
		[[nodiscard]] auto Find(const Map& a_map, const std::vector<std::string>& a_longestFirst, std::string_view a_key)
		{
			if (auto it = a_map.find(a_key); it != a_map.end()) {
				return it;
			}
			for (const auto& k : a_longestFirst) {
				if (k.size() < a_key.size() && a_key.find(k) != std::string_view::npos) {
					return a_map.find(k);
				}
			}
			return a_map.end();
		}

		template <class Map>
		[[nodiscard]] std::vector<std::string> LongestFirst(const Map& a_map)
		{
			std::vector<std::string> keys;
			keys.reserve(a_map.size());
			for (const auto& k : a_map | std::views::keys) {
				keys.push_back(k);
			}
			std::ranges::sort(keys, [](const auto& a, const auto& b) { return a.size() != b.size() ? a.size() > b.size() : a < b; });
			return keys;
		}

		// RE::Light reads an effect shader's editor ID through powerofthree's Tweaks (clib_util::editorID) - the game keeps
		// none for this form type - and so does this, through the shared Po3Tweaks.h (Tweaks first, then the form's own)
		[[nodiscard]] std::string EditorIdOf(const RE::TESForm* a_form) { return Po3Tweaks::EditorID(a_form); }

		// RE::Light's enchantment light (ShaderReferenceEffect::Init): a config by the shader's form, else by its
		// lower-cased editor ID as an EXACT `meshPath` key (findConfigsForMeshPath is a plain lookup, no substring)
		void FindShaderOwners()
		{
			auto* dh = RE::TESDataHandler::GetSingleton();
			if (!dh) {
				return;
			}
			std::size_t named = 0;
			for (const auto* shader : dh->GetFormArray<RE::TESEffectShader>()) {
				if (!shader) {
					continue;
				}
				if (auto it = gBaseOwner.find(shader->GetFormID()); it != gBaseOwner.end()) {
					gShaderOwner.emplace(shader->GetFormID(), it->second);
					continue;
				}
				const auto id = Lower(EditorIdOf(shader));
				named += id.empty() ? 0 : 1;
				if (auto it = id.empty() ? gMeshOwner.end() : gMeshOwner.find(id); it != gMeshOwner.end()) {
					gShaderOwner.emplace(shader->GetFormID(), it->second);
				}
			}
			SKSE::log::info("enchantment lights: {} effect shader(s) are ours, {} of {} had an editor ID ({})", gShaderOwner.size(), named,
				dh->GetFormArray<RE::TESEffectShader>().size(), Po3TweaksText::Describe(Po3Tweaks::StateNow()));
		}

		// a per-form answer, worked out once and cached. A form made while the game runs (its ID starts FF) is never cached:
		// those IDs are handed out again to other forms after a load, so a cached answer could be another form's (the audit,
		// 2026-10-14)
		template <class V, class F>
		[[nodiscard]] V Cached(std::unordered_map<RE::FormID, V>& a_cache, const RE::TESForm* a_base, F&& a_work)
		{
			const auto id = a_base->GetFormID();
			if ((id >> 24) == 0xFF) {
				return a_work();
			}
			{
				std::lock_guard l{ gCacheLock };
				if (auto it = a_cache.find(id); it != a_cache.end()) {
					return it->second;
				}
			}
			const V         value = a_work();
			std::lock_guard l{ gCacheLock };
			return a_cache.emplace(id, value).first->second;
		}
	}

	std::string MeshKey(std::string_view a_path)
	{
		if (const auto slash = a_path.find_last_of("\\/"); slash != std::string_view::npos) {
			a_path.remove_prefix(slash + 1);
		}
		std::string out = Lower(a_path);
		if (out.size() > 4 && out.ends_with(".nif")) {
			out.resize(out.size() - 4);
		}
		return out;
	}

	// The full key, for two mods' art under one file name: a `hand` line may name the whole path, looked up before the
	// bare name. Same rule as relightgen.path_key: lowercase, backslashes, no leading `meshes\`, no `.nif`.
	std::string PathKey(std::string_view a_path)
	{
		std::string out = Lower(a_path);
		std::ranges::replace(out, '/', '\\');
		const auto first = out.find_first_not_of('\\');
		out.erase(0, first == std::string::npos ? out.size() : first);
		if (out.starts_with("meshes\\")) {
			out.erase(0, 7);
		}
		if (out.size() > 4 && out.ends_with(".nif")) {
			out.resize(out.size() - 4);
		}
		return out;
	}

	namespace
	{
		// a base form Illuminated - Creature Lighting NG lights through RE::Light by base ID (its creature records on the models we
		// share): RE::Light looks base IDs up first and lights it by Creatures' config, so no switch, slider or tint of ours touches
		// it (CreatureBases.h, tested off the game). Only Creatures' own folder is read, once at data load
		constexpr std::string_view     kConfigs = "Data/SKSE/Plugins/ReLight/Configs";
		std::unordered_set<RE::FormID> gCreatureBases;

		void ReadCreatureBases()
		{
			gCreatureBases.clear();
			std::size_t     files = 0;
			std::size_t     bad = 0;
			std::error_code ec;
			for (fs::directory_iterator top{ fs::path(kConfigs), ec }, end; !ec && top != end; top.increment(ec)) {
				std::error_code topEc;
				if (!top->is_directory(topEc) || !CreatureBases::CreaturesFolder(Fade::PathText(top->path().filename()))) {
					continue;
				}
				std::error_code inEc;
				for (fs::recursive_directory_iterator it{ top->path(), inEc }, inEnd; !inEc && it != inEnd; it.increment(inEc)) {
					std::error_code entryEc;
					// exactly as Light Placer takes a file (its Manager.cpp: an exact ".json"): a ".JSON" it never reads lights nothing
					if (it->path().extension() != ".json" || !it->is_regular_file(entryEc)) {
						continue;
					}
					std::ifstream     in(it->path(), std::ios::binary);
					const std::string text{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
					const auto        tokens = CreatureBases::BaseTokens(text);
					if (!tokens) {
						++bad;
						continue;
					}
					++files;
					for (const auto& token : *tokens) {
						if (const auto form = ResolveBase(token)) {
							gCreatureBases.insert(form);
						}
					}
				}
			}
			SKSE::log::info("data: {} base form(s) Creatures lights through RE::Light are left to it ({} file(s) read, {} did not)",
				gCreatureBases.size(), files, bad);
		}

		// every projectile only creatures' spells fire (the Spriggan Matron's swarm sprays): no row of ours, Creatures installed or not.
		// Filled once at data load, read only after
		std::unordered_set<const RE::BGSProjectile*> gCreatureProjectiles;
	}

	void LoadData()
	{
		gOptions.clear();
		gMeshOwner.clear();
		gBaseOwner.clear();
		gStreams.clear();
		gHeld.clear();
		gHeldBase.clear();
		gBody.clear();
		gCloud.clear();
		gBodyBase.clear();
		gHands.clear();
		gSprayLights.clear();
		gBeamLights.clear();
		gRecordColors.clear();
		gHandFx.clear();
		gMeshTints.clear();
		gBaseTints.clear();
		gShaderOwner.clear();
		{
			std::lock_guard l{ gCacheLock };
			gOwnerCache.clear();
			gStreamCache.clear();
			gTintCache.clear();
			gHeldCache[0].clear();
			gHeldCache[1].clear();
			gBodyCache.clear();
		}
		gFiles = 0;
		std::vector<fs::path> files;
		std::error_code       ec;
		for (fs::directory_iterator it{ fs::path(kFolder), ec }, end; !ec && it != end; it.increment(ec)) {
			std::error_code one;  // one unreadable entry is skipped, the walk goes on
			if (it->path().extension() == ".txt" && it->is_regular_file(one)) {
				files.push_back(it->path());
			}
		}
		if (ec) {
			SKSE::log::warn("data: the folder could not be read to its end ({}); the files after that point were not read", ec.message());
		}
		std::ranges::sort(files);
		const fs::path  oldDynamicWards{ kOldDynamicWards };
		std::error_code oldEc;  // its own: the folder scan's ec above stays that scan's
		if (fs::is_regular_file(oldDynamicWards, oldEc) &&
			std::ranges::none_of(files, [&](const fs::path& f) { return f.filename() == oldDynamicWards.filename(); })) {
			files.push_back(oldDynamicWards);
		}
		std::size_t bad = 0;
		for (const auto& f : files) {
			if (ReadFile(f)) {
				++gFiles;
			} else {
				++bad;
				SKSE::log::warn("{} does not read - its lights stay as RE::Light makes them", Fade::PathText(f.filename()));
			}
		}
		ReadCreatureBases();
		gCreatureProjectiles = CreatureSpells::AtDataLoad().projectiles;
		SKSE::log::info("data: {} projectile(s) only creatures' spells fire are left to Creatures (no row of ours)", gCreatureProjectiles.size());
#ifdef FADE_DEBUG_PAGE
		// the testing DLL names each one, so the derived set can be read against the old named list
		for (const auto* projectile : gCreatureProjectiles) {
			SKSE::log::info("[STREAM-CREATURE] {}", EditorIdOf(projectile));
		}
#endif
		gKeysLongestFirst = LongestFirst(gMeshOwner);
		FindShaderOwners();
		gStreamKeysLongestFirst = LongestFirst(gStreams);
		gTintKeysLongestFirst = LongestFirst(gMeshTints);
		for (auto& list : gHands | std::views::values) {
			std::ranges::stable_sort(list, std::greater{}, &Hand::order);
		}
		for (auto& list : gMeshTints | std::views::values) {
			std::ranges::stable_sort(list, std::greater{}, &Tint::order);
		}
		for (auto& list : gBaseTints | std::views::values) {
			std::ranges::stable_sort(list, std::greater{}, &Tint::order);
		}
		gMenuOrder.resize(gOptions.size());
		std::iota(gMenuOrder.begin(), gMenuOrder.end(), std::size_t{ 0 });
		std::ranges::stable_sort(gMenuOrder, [](std::size_t a, std::size_t b) {
			const auto& x = gOptions[a];
			const auto& y = gOptions[b];
			return x.menu != y.menu ? x.menu < y.menu : x.id < y.id;
		});
		const auto switches = std::ranges::count_if(gOptions, &Option::switchable);
		SKSE::log::info(
			"data: {} file(s) read, {} did not; {} switch(es), {} object key(s), {} form(s), {} stream(s), {} hand key(s), "
			"{} tint(s), {} held weapon light(s), {} body light(s)",
			gFiles, bad, switches, gMeshOwner.size(), gBaseOwner.size(), gStreams.size(), gHands.size(),
			gMeshTints.size() + gBaseTints.size(), gHeld.size() + gHeldBase.size(), gBody.size());
	}

	std::vector<Option>& Options() { return gOptions; }
	std::size_t          DataFiles() { return gFiles; }

	const std::vector<std::size_t>& OptionsInMenuOrder() { return gMenuOrder; }

	std::size_t OptionOf(const RE::TESForm* a_base)
	{
		if (!a_base) {
			return kNone;
		}
		return Cached(gOwnerCache, a_base, [&] {
			if (auto it = gBaseOwner.find(a_base->GetFormID()); it != gBaseOwner.end()) {
				return it->second;
			}
			if (CreatureBases::LeftToCreatures(a_base->GetFormID(), gCreatureBases, gBaseOwner)) {
				return kNone;
			}
			const auto key = KeyOf(a_base);
			const auto it = key.empty() ? gMeshOwner.cend() : Find(gMeshOwner, gKeysLongestFirst, key);
			return it != gMeshOwner.cend() ? it->second : kNone;
		});
	}

	std::size_t OptionOfShader(const RE::TESEffectShader* a_shader)
	{
		const auto it = a_shader ? gShaderOwner.find(a_shader->GetFormID()) : gShaderOwner.end();
		return it != gShaderOwner.end() ? it->second : kNone;
	}

	bool OptionLit(std::size_t a_option)
	{
		if (a_option >= gOptions.size()) {
			return true;
		}
		const auto& o = gOptions[a_option];
		return (!o.switchable || o.on) && (!o.weapons || WeaponLightsOn());
	}

	bool CreatureProjectile(const RE::TESForm* a_base)
	{
		// the creature bolts, cones and breaths Creatures 1.1 lights (Illuminated's StreamLights.cpp list), and every projectile only
		// creatures' spells fire: no row or raised light of ours on them, with Creatures installed or not - the player's own
		// projectiles on the same models keep theirs (rule file 6 1.3, the paired drop)
		static constexpr std::array<std::string_view, 8> kCreatureProjectiles{ "shockboltaimdwarvenspider", "dragonicespikevolleyprojectile",
			"dragonicespikevolleyprojectile_aos", "dragonvoicealduinendtimesprojectile", "dragonfireprojectile02", "duncgalduinfireprojectile",
			"dragonfrostprojectile01", "dragonfrostprojectile01_aos" };
		const auto*                                      projectile = a_base ? a_base->As<RE::BGSProjectile>() : nullptr;
		return projectile && (gCreatureProjectiles.contains(projectile) ||
								 std::ranges::find(kCreatureProjectiles, Lower(EditorIdOf(a_base))) != kCreatureProjectiles.end());
	}

	const Stream* StreamOf(const RE::TESForm* a_base)
	{
		// the Dwarven Spider's bolt (Skyrim.esm 0x4EFDF) is Illuminated - Creature Lighting NG's, row and light; the other bolts on its
		// model (Storm Calling's) keep ours
		constexpr RE::FormID kCreatureBolt = 0x0004EFDF;
		if (!a_base || gStreams.empty() || a_base->GetFormID() == kCreatureBolt || CreatureBases::LeftToCreatures(a_base->GetFormID(), gCreatureBases, gBaseOwner)) {
			return nullptr;
		}
		return Cached(gStreamCache, a_base, [&]() -> const Stream* {
			if (CreatureProjectile(a_base)) {
				return nullptr;
			}
			const auto key = KeyOf(a_base);
			const auto it = key.empty() ? gStreams.cend() : Find(gStreams, gStreamKeysLongestFirst, key);
			return it != gStreams.cend() ? &it->second : nullptr;
		});
	}

	namespace
	{
		// the model paths of the game's own projectiles and explosions: the art the picks recolor, whoever's form wears it.
		// The full path: a mod's own model that only shares the file name (Flames of Coldharbour's) keeps its own color
		[[nodiscard]] bool GameArtPath(const std::string& a_path)
		{
			static const auto keys = [] {
				std::unordered_set<std::string>           out;
				constexpr std::array<std::string_view, 5> kGame{ "skyrim.esm", "update.esm", "dawnguard.esm", "hearthfires.esm", "dragonborn.esm" };
				const auto                                add = [&](const RE::TESForm* a_form) {
					const auto* file = a_form ? a_form->GetFile(0) : nullptr;
					if (file && std::ranges::find(kGame, Lower(file->GetFilename())) != kGame.end()) {
						if (auto key = PathKeyOf(a_form); !key.empty()) {
							out.insert(std::move(key));
						}
					}
				};
				for (const auto* proj : LightKit::FormsOf<RE::BGSProjectile>()) {
					add(proj);
				}
				for (const auto* expl : LightKit::FormsOf<RE::BGSExplosion>()) {
					add(expl);
				}
				for (const auto* hazard : LightKit::FormsOf<RE::BGSHazard>()) {
					add(hazard);
				}
				return out;
			}();
			return keys.contains(a_path);
		}

		// the hazards a spell leaves: a Spawn Hazard effect's, the wall pieces an effect's impact data places (Wall of Flames ...),
		// and the burning ground its explosion places - a trap's hazard is not one
		[[nodiscard]] bool SpellHazard(const RE::TESForm* a_form)
		{
			static const auto hazards = [] {
				std::unordered_set<const RE::TESForm*> out;
				const auto                             addPlaced = [&out](const RE::BGSExplosion* a_expl) {
					if (a_expl) {
						out.insert(a_expl->data.impactPlacedObject);
					}
				};
				for (const auto* mgef : LightKit::FormsOf<RE::EffectSetting>()) {
					if (!mgef) {
						continue;
					}
					if (mgef->HasArchetype(RE::EffectSetting::Archetype::kSpawnHazard)) {
						out.insert(mgef->data.associatedForm);
					}
					if (const auto* set = mgef->data.impactDataSet) {
						for (const auto& entry : set->impactMap) {
							out.insert(entry.second ? entry.second->hazard : nullptr);
						}
					}
					addPlaced(mgef->data.explosion);
					if (const auto* proj = mgef->data.projectileBase) {
						addPlaced(proj->data.explosionType);
					}
				}
				out.erase(nullptr);
				return out;
			}();
			return hazards.contains(a_form);
		}

		// a projectile, explosion or spell hazard of the game's own art wears its element's hand color for the pick, ahead of the
		// pick's tint lines, so every light of the spell is one color; atronach and wraith art is left to the elementals' own mods
		[[nodiscard]] const RE::NiColor* ElementHandColor(const RE::TESForm* a_base, const std::string& a_key)
		{
			if (!a_base || !(a_base->Is(RE::FormType::Projectile) || a_base->Is(RE::FormType::Explosion) || a_base->Is(RE::FormType::Hazard)) ||
				a_key.empty() || (a_base->Is(RE::FormType::Hazard) && !SpellHazard(a_base)) || !GameArtPath(PathKeyOf(a_base))) {
				return nullptr;
			}
			const auto has = [&](std::string_view a_word) { return a_key.find(a_word) != std::string::npos; };
			if (has("atronach") || has("wraith")) {
				return nullptr;
			}
			const std::string_view hand = has("shock") || has("lightning") || has("spark") ? "shockhandeffects" :
			                              has("fire") || has("flame")                      ? "fireball01handeffects" :
			                              has("frost") || (has("ice") && !has("voice"))    ? "frostbolthandfx01" :
			                                                                                 "";
			if (hand.empty()) {
				return nullptr;
			}
			if (const auto t = gMeshTints.find(hand); t != gMeshTints.end()) {
				if (const auto* layer = FirstActive(t->second)) {
					return &layer->color;
				}
			}
			const auto  h = gHands.find(hand);
			const auto* layer = h != gHands.end() ? FirstActive(h->second) : nullptr;
			return layer ? &layer->color : nullptr;
		}
	}

	const RE::NiColor* HandColorOf(const RE::TESForm* a_base)
	{
		return a_base && !CreatureBases::LeftToCreatures(a_base->GetFormID(), gCreatureBases, gBaseOwner) ? ElementHandColor(a_base, KeyOf(a_base)) : nullptr;
	}

	std::optional<RE::NiColor> TintOf(const RE::TESForm* a_base)
	{
		// Radiant Bow's Sky Rune flames and Hallowed Bolt burst wear its Sky impact pick (RadiantBowColors.cpp), ahead of the cache:
		// the pick changes in its MCM, not with ours. Handed out by value, so no thread or later ask overwrites a kept color
		if (a_base && (a_base->Is(RE::FormType::Hazard) || a_base->Is(RE::FormType::Explosion))) {
			const auto* model = a_base->As<RE::TESModel>();
			const bool  hazard = a_base->Is(RE::FormType::Hazard);
			if (const auto pick = model ? RadiantBowSkyColor(model->GetModel() ? model->GetModel() : "", hazard) : std::nullopt) {
				return pick;
			}
		}
		if (!a_base || (gMeshTints.empty() && gBaseTints.empty() && gHands.empty()) || CreatureBases::LeftToCreatures(a_base->GetFormID(), gCreatureBases, gBaseOwner)) {
			return std::nullopt;
		}
		const auto byValue = [](const RE::NiColor* a_color) { return a_color ? std::optional{ *a_color } : std::nullopt; };
		const auto work = [&]() -> const RE::NiColor* {
			const auto key = KeyOf(a_base);
			if (const auto* hand = ElementHandColor(a_base, key)) {
				return hand;
			}
			if (auto it = gBaseTints.find(a_base->GetFormID()); it != gBaseTints.end()) {
				if (const auto* layer = FirstActive(it->second)) {
					return &layer->color;
				}
			}
			if (key.empty()) {
				return nullptr;
			}
			// RE::Light's rule (Find), over the keys a layer that counts now lights: the exact key, else the longest contained
			const auto active = [](const auto a_it) { return a_it != gMeshTints.cend() ? FirstActive(a_it->second) : nullptr; };
			if (const auto* layer = active(gMeshTints.find(key))) {
				return &layer->color;
			}
			for (const auto& k : gTintKeysLongestFirst) {
				if (k.size() < key.size() && key.find(k) != std::string::npos) {
					if (const auto* layer = active(gMeshTints.find(k))) {
						return &layer->color;
					}
				}
			}
			return nullptr;
		};
		// cached as Cached does, with the epoch: an answer worked out while a pick changed is read again on the next ask
		const auto id = a_base->GetFormID();
		if ((id >> 24) == 0xFF) {
			return byValue(work());
		}
		const auto epoch = TintEpoch();
		{
			std::lock_guard l{ gCacheLock };
			if (const auto it = gTintCache.find(id); it != gTintCache.end() && it->second.first == epoch) {
				return byValue(it->second.second);
			}
		}
		const auto*     value = work();
		std::lock_guard l{ gCacheLock };
		gTintCache.insert_or_assign(id, std::pair{ epoch, value });
		return byValue(value);
	}

	bool PickActive(int a_group, int a_choice) { return a_group < 0 || ArtPick(a_group) == a_choice; }

	void ArtPickChanged()
	{
		{
			std::lock_guard l{ gCacheLock };
			gTintCache.clear();
		}
		gTintEpoch.fetch_add(1, std::memory_order_release);
		NoteSliderLook();
	}

	// a Radiant Bow pick changed in its own menu moves it on too (RadiantBowColors.cpp)
	std::uint32_t TintEpoch() { return gTintEpoch.load(std::memory_order_acquire) + RadiantBowGeneration(); }

	namespace
	{
		// every model path the held answer reads, as one word: a pooled path is one address per text, so a mod's script re-modelling
		// the item while the game runs (SetModelPath) gives another word, and the cached answer is worked out again
		[[nodiscard]] std::uintptr_t ModelsOf(const RE::TESBoundObject* a_item, bool a_firstPerson)
		{
			std::uintptr_t words = 0;
			const auto     add = [&](const RE::TESModel* a_model) {
				words = words * 31 + reinterpret_cast<std::uintptr_t>(a_model ? a_model->GetModel() : nullptr);
			};
			if (const auto* armor = a_item->As<RE::TESObjectARMO>()) {
				add(&armor->worldModels[RE::SEXES::kMale]);
				for (const auto* addon : armor->armorAddons) {
					if (addon) {
						for (const auto& model : addon->bipedModels) {
							add(&model);
						}
					}
				}
				return words;
			}
			add(a_item->As<RE::TESModel>());
			const auto* weapon = a_firstPerson ? a_item->As<RE::TESObjectWEAP>() : nullptr;
			const auto* first = weapon ? weapon->firstPersonModelObject : nullptr;
			add(first ? first->As<RE::TESModel>() : nullptr);
			return words;
		}
	}

	const Stream* HeldOf(const RE::TESBoundObject* a_item, bool a_firstPerson)
	{
		if (!a_item || (gHeld.empty() && gHeldBase.empty())) {
			return nullptr;
		}
		// a form made while the game runs (FF) is never cached, as Cached
		const auto id = a_item->GetFormID();
		const bool keep = (id >> 24) != 0xFF;
		const auto models = ModelsOf(a_item, a_firstPerson);
		auto&      cache = gHeldCache[a_firstPerson ? 1 : 0];
		if (keep) {
			std::lock_guard l{ gCacheLock };
			if (const auto it = cache.find(id); it != cache.end() && it->second.models == models) {
				return it->second.stream;
			}
		}
		const Stream* stream = [&]() -> const Stream* {
			const auto pathOf = [](const RE::TESModel* a_model) -> const char* {
				const char* path = a_model ? a_model->GetModel() : nullptr;
				return path && *path ? path : nullptr;
			};
			const auto modelOf = [](const RE::TESForm* a_form) { return a_form ? a_form->As<RE::TESModel>() : nullptr; };
			// a shield's models live in its biped form, which no TESModel cast reaches
			const auto*         armor = a_item->As<RE::TESObjectARMO>();
			const RE::TESModel* own = armor ? &armor->worldModels[RE::SEXES::kMale] : modelOf(a_item);
			// a light by form that names a model stands down on any other: a mod re-modelling the weapon lights its own model
			if (auto it = gHeldBase.find(a_item->GetFormID()); it != gHeldBase.end()) {
				const char* path = it->second.model.empty() ? nullptr : pathOf(own);
				if (it->second.model.empty() || (path && PathKey(path) == it->second.model)) {
					return &it->second;
				}
			}
			// exact: a weapon's own mesh by its full path first (two mods' staves can share a file name), then its bare name -
			// never a key inside another. In first person the game draws the first-person model, which a config may light
			const auto find = [&](const RE::TESModel* a_model) -> const Stream* {
				const char* path = pathOf(a_model);
				if (!path) {
					return nullptr;
				}
				auto it = gHeld.find(PathKey(path));
				if (it == gHeld.end()) {
					it = gHeld.find(MeshKey(path));
				}
				return it != gHeld.end() ? &it->second : nullptr;
			};
			if (armor) {
				if (const Stream* s = find(own)) {
					return s;
				}
				for (const auto* addon : armor->armorAddons) {
					if (!addon) {
						continue;
					}
					for (const auto& model : addon->bipedModels) {
						if (const Stream* s = find(&model)) {
							return s;
						}
					}
				}
				return nullptr;
			}
			const auto*   weapon = a_item->As<RE::TESObjectWEAP>();
			const Stream* first = a_firstPerson && weapon ? find(modelOf(weapon->firstPersonModelObject)) : nullptr;
			return first ? first : find(own);
		}();
		if (keep) {
			std::lock_guard l{ gCacheLock };
			cache.insert_or_assign(id, HeldAnswer{ models, stream });
		}
		return stream;
	}

	const Stream* BodyOf(const RE::BGSArtObject* a_art)
	{
		if (!a_art || gBody.empty()) {
			return nullptr;
		}
		// exact, as RE::Light's enchantment light and our held lights match: the art's model by its full path, then its bare
		// name - never a key inside another (the silver bowls, 2.2)
		return Cached(gBodyCache, a_art, [&]() -> const Stream* {
			const char* path = a_art->GetModel();
			if (!path || !*path) {
				return nullptr;
			}
			auto it = gBody.find(PathKey(path));
			if (it == gBody.end()) {
				it = gBody.find(MeshKey(path));
			}
			return it != gBody.end() ? &it->second : nullptr;
		});
	}

	const Stream* BodyOf(const RE::TESEffectShader* a_shader)
	{
		const auto it = a_shader ? gBodyBase.find(a_shader->GetFormID()) : gBodyBase.end();
		return it != gBodyBase.end() ? &it->second : nullptr;
	}

	std::vector<RE::TESEffectShader*> BodyShaders()
	{
		std::vector<RE::TESEffectShader*> out;
		for (const auto& entry : gBodyBase) {
			if (auto* shader = RE::TESForm::LookupByID<RE::TESEffectShader>(entry.first)) {
				out.push_back(shader);
			}
		}
		return out;
	}

	const Stream* CloudOf(const RE::BGSProjectile* a_projectile)
	{
		// exact, as `body` matches: the cone's model by its full path, then its bare name (asked once, at data load)
		const char* path = a_projectile && !gCloud.empty() ? a_projectile->GetModel() : nullptr;
		if (!path || !*path) {
			return nullptr;
		}
		auto it = gCloud.find(PathKey(path));
		if (it == gCloud.end()) {
			it = gCloud.find(MeshKey(path));
		}
		return it != gCloud.end() ? &it->second : nullptr;
	}

	const StringMap<std::vector<Hand>>&   Hands() { return gHands; }
	const std::unordered_set<RE::FormID>& SprayLightRecords() { return gSprayLights; }
	const std::unordered_set<RE::FormID>& BeamLightRecords() { return gBeamLights; }

	std::optional<RE::Color> RecordColor(RE::FormID a_record)
	{
		const auto it = gRecordColors.find(a_record);
		return it == gRecordColors.end() ? std::nullopt : std::optional<RE::Color>(it->second.color);
	}

	const HandFx* HandFxOf(std::string_view a_key)
	{
		const auto it = gHandFx.find(a_key);
		return it == gHandFx.end() ? nullptr : &it->second;
	}
}
