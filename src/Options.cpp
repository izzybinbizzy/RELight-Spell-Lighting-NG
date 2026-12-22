// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
// GPL-3.0-or-later; see LICENSE and the notice at the top of main.cpp.
//
// The switches: every tick-box option the installer put down gets one, and a switched-off option's lights are
// put out while the game runs.
//
// How a light is matched to an option:
//   - RE::Light names every light it makes from a config "RL" + the node it hung it on (LightManager.cpp),
//     so the two letters leave every other light in the game alone;
//   - the light hangs under the object's own 3D, so walking up its parents to the reference gives the object;
//   - the reference's base form is what the data files name, by form or by mesh key (Data.cpp);
//   - an ENCHANTMENT light is the exception: RE::Light hangs it on the weapon node of the ACTOR holding the weapon
//     (ShaderReferenceEffect::Init, LightAttachmentHooks.cpp) and marks it `fadeAmount = 5`, so the walk up finds the
// actor, whose base no data file names (so those options counted 0 lit). Each
//     frame every live effect shader of ours is walked the way RE::Light attached to it, and the marked lights under
//     its root belong to the option whose data names that shader's editor ID.
//
// It never edits a config, a record or a file. A light it puts out is held in a list and given back the
// moment the switch is turned on again.
//
// THREADS: the lists are the main thread's only. A 3D-load hook (a loader thread) only notes the object; the player update puts a
// switched-off option's lights out and takes them in (Hooks.cpp TakeMagicLoads: CullOptionLightsUnder -> AdoptOptionLights). The per-frame walk remembers what
// it worked out about each light (gKnown) and asks again only when that light is new to it, or is a different light at
// the same address (its name or parent changed) - the walk up to the reference and the data lookup are not done for every
// light every frame.

#include "DataText.h"
#include "Plugin.h"
#include "VibrantLights.h"

#include <unordered_set>

namespace Plugin
{
	namespace
	{
		struct Held
		{
			RE::NiLight* light{ nullptr };  // held in Keep.cpp; ForgetOptionLights drops it here before it is freed
			std::size_t  option{ 0 };
			bool         enchant{ false };
		};
		std::vector<Held>                      gHeldOut;
		std::unordered_set<const RE::NiLight*> gHeldSet;  // the same lights, to answer "is it held out" without a walk
		// this frame's lights, sorted by light once the walk is done (FindEnchantLights) and searched by halves; the storage is
		// kept from frame to frame
		std::vector<std::pair<const RE::NiLight*, std::size_t>> gEnchant;      // enchantment lights -> option
		std::vector<std::pair<const RE::NiLight*, Strength>>    gEnchantKind;  // the same lights -> the strength they take
		// this frame's flesh-spell lights under FleshFX -> the hue they are drawn in (LightKit.h FleshFx; Brightness.cpp)
		std::vector<std::pair<const RE::NiLight*, const RE::NiColor*>> gFlesh;
		std::unordered_set<const RE::TESEffectShader*>                 gFleshMissLogged;  // flesh shaders whose light was not found, said once each
		std::vector<RE::NiLight*>                                      gSheathedOut;      // held in Keep.cpp; put out by the sheathed net below

		// what the per-frame walk worked out about a light, with what identifies it (a freed light's address can be reused)
		struct Known
		{
			const void*   name{ nullptr };    // the light's name text (RE::Light's "RL..." name is set once, at creation)
			const void*   parent{ nullptr };  // the node it hangs on
			std::size_t   option{ kNone };    // kNone: not one of ours (or not RE::Light's)
			std::uint32_t frame{ 0 };         // last seen; a light unseen for a while is forgotten
			bool          owned{ true };      // false: RE::Light's light with no reference found yet - asked again next walk
			std::uint8_t  tries{ 0 };         // how often an unowned light was asked: a true orphan stops being asked
			int           nature{ -1 };       // the nature kind of its object's model (NatureKind.h index), -1 for none
		};
		constexpr std::uint8_t                        kOwnerTries = 30;
		std::unordered_map<const RE::NiLight*, Known> gKnown;
		std::uint32_t                                 gFrame = 0;

		// A hazard or explosion model whose root is a plain NiNode (Frost's and Storms' walls) is stored with no reference on its tree,
		// so a light under it had no switch, twin net or slider. Its Load3D (Hooks.cpp) hands us the pair; any thread, locked
		struct PlainRoot
		{
			RE::FormID                ref{ 0 };
			const RE::TESBoundObject* base{ nullptr };
		};
		std::unordered_map<const RE::NiAVObject*, PlainRoot> gPlainRoots;
		std::mutex                                           gPlainRootsLock;
		constexpr std::size_t                                kPlainRootsPrune = 256;

		// the noted reference still stands with the same base. Not its stored 3D: RE::Light's twin may hang on an earlier root, and a
		// root still loading has none; a node reused for another piece of the same base answers the same option, strength and tint
		[[nodiscard]] bool StillOwns(const RE::TESObjectREFR* a_ref, const PlainRoot& a_root)
		{
			return a_ref && a_ref->GetBaseObject() == a_root.base;
		}

		RE::TESObjectREFR* PlainRootOwner(const RE::NiAVObject* a_obj)
		{
			std::lock_guard l{ gPlainRootsLock };
			if (gPlainRoots.empty()) {
				return nullptr;
			}
			for (const auto* o = a_obj; o; o = o->parent) {
				if (const auto it = gPlainRoots.find(o); it != gPlainRoots.end()) {
					auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(it->second.ref);
					return StillOwns(ref, it->second) ? ref : nullptr;
				}
			}
			return nullptr;
		}

		// where RE::Light attached for this effect (GetReferenceAttachRoot, then the third-person node of the same name)
		RE::NiAVObject* EnchantRootOf(RE::ShaderReferenceEffect* a_effect)
		{
			if (const auto* weap = skyrim_cast<RE::WeaponEnchantmentController*>(a_effect->controller); weap && !weap->shader) {
				return nullptr;
			}
			auto*      root = a_effect->GetAttachRoot();
			const auto ref = a_effect->target.get();
			if (!root || !ref) {
				return nullptr;
			}
			if (auto* third = ref->Get3D(false)) {
				if (auto* same = third->GetObjectByName(root->name)) {
					root = same;
				}
			}
			return root;
		}

		// one entry per light, found by halves: a big fight has hundreds
		template <class T>
		[[nodiscard]] const T* Find(const std::vector<std::pair<const RE::NiLight*, T>>& a_list, const RE::NiLight* a_light)
		{
			const auto it = std::ranges::lower_bound(a_list, a_light, {}, &std::pair<const RE::NiLight*, T>::first);
			return it != a_list.end() && it->first == a_light ? &it->second : nullptr;
		}

		// a shader on a body that is no weapon's enchantment (a flesh spell) is a glow on people; a weapon's takes the enchanted weapons'
		// strength where the Enchanted weapons switch counts its option (not the artifacts' or a bound weapons')
		[[nodiscard]] Strength EnchantKindOf(RE::ShaderReferenceEffect* a_effect, std::size_t a_option)
		{
			const auto  ref = a_effect->target.get();
			const auto* weapon = skyrim_cast<RE::WeaponEnchantmentController*>(a_effect->controller);
			if (ref && ref->As<RE::Actor>() && !weapon) {
				return Strength::kGlows;
			}
			// a staff or a bound weapon keeps Brightness alone, as the Enchanted weapons switch leaves it lit
			if (weapon && weapon->lastWeapon && (weapon->lastWeapon->IsStaff() || weapon->lastWeapon->IsBound())) {
				return Strength::kNone;
			}
			const auto& opts = Options();
			return a_option < opts.size() && DataText::EnchantedOption(opts[a_option].name) ? Strength::kEnchanted : Strength::kNone;
		}

		// this frame's enchantment lights of ours, sorted by light so each pass finds one by halves (a big fight has hundreds).
		// A flesh spell's shader (FleshFX's look winning on it) hangs on the caster's body: RE::Light puts a config with no
		// attach path straight under the effect's root (found the way RE::Light finds it, EnchantRootOf), so only a light
		// hanging DIRECTLY on that root is its light - an enchanted weapon's light deeper under the same actor keeps its color.
		void FindEnchantLights()
		{
			gEnchant.clear();
			gEnchantKind.clear();
			gFlesh.clear();
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!lists) {
				return;
			}
			// a blade in Vibrant Weapons EAE's art is lit by its enchantment's shader as any other: that light answers to the Vibrant option
			const auto vibrant = VibrantLights::Arts().empty() ? kNone : VibrantOption();
			lists->ForEachShaderEffect([vibrant](RE::ShaderReferenceEffect* a_effect) {
				const auto own = a_effect ? OptionOfShader(a_effect->effectData) : kNone;
				auto       opt = own;
				if (opt != kNone && vibrant != kNone && VibrantLights::OnBlade(skyrim_cast<RE::WeaponEnchantmentController*>(a_effect->controller))) {
					opt = vibrant;
				}
				auto* root = opt != kNone ? EnchantRootOf(a_effect) : nullptr;
				if (root) {
					const auto* hue = LightKit::FleshFx::HueOf(a_effect->effectData);
					const auto  kind = EnchantKindOf(a_effect, own);  // an artifact in that art stays an artifact
					std::size_t direct = 0;
					std::size_t deeper = 0;
					RE::BSVisit::TraverseScenegraphLights(root, [opt, hue, root, kind, &direct, &deeper](RE::NiPointLight* a_light) {
						if (hue && IsEnchantLight(a_light)) {
							if (a_light->parent == root) {
								gFlesh.emplace_back(a_light, hue);
								++direct;
							} else {
								++deeper;
							}
						}
						if (IsEnchantLight(a_light)) {
							gEnchant.emplace_back(a_light, opt);
							// a body shader's own light hangs straight on the body: a weapon's light deeper under that actor is its weapon effect's
							if (kind != Strength::kGlows || a_light->parent == root) {
								gEnchantKind.emplace_back(a_light, kind);
							}
						}
						return RE::BSVisit::BSVisitControl::kContinue;
					});
					// RE::Light's lights under the body but none straight on it: the flesh light is not where it was expected, so
					// it keeps its old color - said once per shader, never silent
					if (hue && !direct && deeper && gFleshMissLogged.insert(a_effect->effectData).second) {
						SKSE::log::warn(
							"FleshFX: a flesh spell's RE::Light light was not found directly on its body ({} lights deeper) - "
							"it keeps its old color",
							deeper);
					}
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			// a light named twice: the last effect's option holds (reversed, so a stable sort puts it first), the first effect's hue
			std::ranges::reverse(gEnchant);
			std::ranges::stable_sort(gEnchant, {}, &std::pair<const RE::NiLight*, std::size_t>::first);
			const auto enchantRepeats = std::ranges::unique(gEnchant, {}, &std::pair<const RE::NiLight*, std::size_t>::first);
			gEnchant.erase(enchantRepeats.begin(), enchantRepeats.end());
			std::ranges::reverse(gEnchantKind);
			std::ranges::stable_sort(gEnchantKind, {}, &std::pair<const RE::NiLight*, Strength>::first);
			const auto kindRepeats = std::ranges::unique(gEnchantKind, {}, &std::pair<const RE::NiLight*, Strength>::first);
			gEnchantKind.erase(kindRepeats.begin(), kindRepeats.end());
			std::ranges::stable_sort(gFlesh, {}, &std::pair<const RE::NiLight*, const RE::NiColor*>::first);
			const auto fleshRepeats = std::ranges::unique(gFlesh, {}, &std::pair<const RE::NiLight*, const RE::NiColor*>::first);
			gFlesh.erase(fleshRepeats.begin(), fleshRepeats.end());
		}

		std::size_t LookUpOption(RE::NiLight* a_light, bool& a_owned, int& a_nature)
		{
			a_owned = true;
			a_nature = -1;
			if (!IsReLightLight(a_light)) {
				return kNone;
			}
			if (IsEnchantLight(a_light)) {
				return EnchantOptionOf(a_light);
			}
			auto* ref = ReferenceOf(a_light);
			// a walk can meet a hazard's light in the moment before its Load3D notes the plain root
			a_owned = ref != nullptr;
			a_nature = ref ? NatureIndexOf(ref->GetBaseObject()) : -1;
			return ref ? OptionOf(ref->GetBaseObject()) : kNone;
		}

		// an enchantment light's option follows its effect each frame (an effect can start and stop); any other light's is
		// worked out once and remembered while it is the same light
		std::size_t OptionOfLight(RE::NiLight* a_light)
		{
			if (IsEnchantLight(a_light)) {
				return EnchantOptionOf(a_light);
			}
			auto&       k = gKnown[a_light];
			const void* name = a_light->name.c_str();
			const void* parent = a_light->parent;
			const bool  same = k.frame != 0 && k.name == name && k.parent == parent;
			if (!same || (!k.owned && k.tries < kOwnerTries)) {
				bool               owned = true;
				int                nature = -1;
				const auto         option = LookUpOption(a_light, owned, nature);
				const std::uint8_t tries = same ? static_cast<std::uint8_t>(k.tries + 1) : std::uint8_t{ 0 };
				k = { name, parent, option, gFrame, owned, tries, nature };
			}
			k.frame = gFrame;
			return k.option;
		}

		// all lights off holds every option's lights out here, where lights are culled - never in OptionLit, which the hand lights'
		// discovery reads at load (CodeRabbit, #24: a game started with the switch on found no automatic hand light)
		bool Off(std::size_t a_option) { return a_option != kNone && (AllLightsOff() || !OptionLit(a_option)); }

		// Skyrim.esm's DaedricArtifact keyword: Dawnbreaker and the other artifacts wear RE::Light's own enchantment light, under an enchanted option
		constexpr RE::FormID kDaedricArtifact{ 0x000A8668 };

		// the Enchanted weapons switch (Configs): an enchantment light of ours goes out, unless its option is the artifacts' or a bound weapons', or
		// the weapon in that hand is a staff, a bound weapon or an artifact. A staff's held light steps aside for RE::Light's (Held.cpp), so it must stay lit
		bool EnchantedOut(RE::NiLight* a_light, std::size_t a_option)
		{
			const auto& opts = Options();
			if (EnchantedWeaponsOn() || a_option >= opts.size() || !DataText::EnchantedOption(opts[a_option].name)) {
				return false;
			}
			// a flesh spell's light on the body is no weapon's, whatever the hand holds; an artifact's option keeps its light in any art
			if (EnchantStrengthOf(a_light) != Strength::kEnchanted) {
				return false;
			}
			auto*       ref = ReferenceOf(a_light);
			auto*       actor = ref ? ref->As<RE::Actor>() : nullptr;
			const auto* equipped = [&]() -> RE::TESForm* {
				if (!actor) {
					// in the world: the weapon is the reference's own base
					return ref ? ref->GetBaseObject() : nullptr;
				}
				bool left = false;
				for (const RE::NiAVObject* up = a_light; up && !left; up = up->parent) {
					left = std::string_view(up->name.c_str()) == "SHIELD";
				}
				return actor->GetEquippedObject(left);
			}();
			const auto* weapon = equipped ? equipped->As<RE::TESObjectWEAP>() : nullptr;
			return weapon && !weapon->IsStaff() && !weapon->IsBound() && !weapon->HasKeywordID(kDaedricArtifact);
		}

		// the five nature switches: a light of ours on an object whose model is of a kind switched off goes out
		// like a switched-off option's - its kind read with its option (gKnown), else off its reference now; enchantment lights are no kind
		bool NatureOut(RE::NiLight* a_light)
		{
			if (!AnyNatureOff() || IsEnchantLight(a_light)) {
				return false;
			}
			if (const auto it = gKnown.find(a_light); it != gKnown.end() && it->second.frame != 0) {
				return !NatureLightsOn(it->second.nature);
			}
			auto* ref = ReferenceOf(a_light);
			return ref && !NatureLightsOn(NatureIndexOf(ref->GetBaseObject()));
		}

		bool OffFor(RE::NiLight* a_light, std::size_t a_option, bool a_enchant)
		{
			return Off(a_option) || (a_option != kNone && NatureOut(a_light)) || (a_enchant && EnchantedOut(a_light, a_option));
		}

		void HoldOut(RE::NiLight* a_light, std::size_t a_option, bool a_enchant)
		{
			if (gHeldSet.insert(a_light).second) {
				KeepLight(a_light);
				gHeldOut.push_back({ a_light, a_option, a_enchant });
			}
		}

		// The sheathed net (1.5, three user reports "my enchanted weapons keep glowing even when sheathed"):
		// RE::Light puts its enchantment light out on the sheathe animation's end and lights it again whenever the
		// enchantment effect starts, so a weapon put away some other way, or an effect that restarts on a put-away
		// weapon, could keep it lit. Here an enchantment light on an actor whose weapon is fully SHEATHED is put out every
		// frame, and given back the moment that actor starts to draw. To be removed if RE::Light covers it itself.
		bool FullySheathed(RE::NiLight* a_light)
		{
			auto* ref = ReferenceOf(a_light);
			auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
			return actor && actor->AsActorState()->GetWeaponState() == RE::WEAPON_STATE::kSheathed;
		}

		// a culled enchantment light on a put-away weapon joins the net, which lights it the moment the weapon is drawn
		void SheathOut(RE::NiLight* a_light)
		{
			if (std::ranges::find(gSheathedOut, a_light) == gSheathedOut.end()) {
				KeepLight(a_light);
				gSheathedOut.push_back(a_light);
			}
		}

		void SheathedNet(RE::NiLight* a_light)
		{
			if (!IsEnchantLight(a_light) || a_light->GetAppCulled() || !FullySheathed(a_light)) {
				return;
			}
			a_light->SetAppCulled(true);
			SheathOut(a_light);
		}

		void GiveBackDrawn()
		{
			std::erase_if(gSheathedOut, [](RE::NiLight* a_light) {
				if (FullySheathed(a_light)) {
					return false;
				}
				// a switched-off option keeps it out: it moves to that option's list, which gives it back with the switch
				if (const auto opt = OptionOfLight(a_light); OffFor(a_light, opt, true)) {
					HoldOut(a_light, opt, true);
				} else if (!HeldOutForOption(a_light) && !KeptOutByBudget(a_light)) {
					LightKit::ShowAgain(a_light);
				}
				return true;
			});
		}

		// RE::Light's Load3D hook for hazards attaches its config's light on every load of the hazard's 3D with no check for one
		// already there, so a burning patch can wear two identical lights at one spot. The later twin is put out; the first stays.
		std::vector<const RE::NiLight*> gTwinSeen;  // this frame's hazard lights of RE::Light's, the first of each

		bool SameTwin(const RE::NiLight* a_a, const RE::NiLight* a_b)
		{
			return a_a->parent == a_b->parent && a_a->name == a_b->name &&
			       a_a->GetLightRuntimeData().diffuse == a_b->GetLightRuntimeData().diffuse &&
			       a_a->local.translate.GetDistance(a_b->local.translate) < 0.5f;
		}

		void TwinNet(RE::NiLight* a_light)
		{
			if (!IsReLightLight(a_light) || IsEnchantLight(a_light) || a_light->GetAppCulled() || !a_light->parent) {
				return;
			}
			const auto* ref = ReferenceOf(a_light);
			if (!ref || !ref->Is(RE::FormType::PlacedHazard)) {
				return;
			}
			if (std::ranges::any_of(gTwinSeen, [a_light](const RE::NiLight* a_seen) { return SameTwin(a_seen, a_light); })) {
				a_light->SetAppCulled(true);
				return;
			}
			gTwinSeen.push_back(a_light);
		}

		// RE::Light puts the player's enchantment lights back into the scene only when she goes indoors or outdoors
		// (ReinitializeEnchantmentLights): after an outdoor-to-outdoor fast travel her drawn weapon's light stays out of it until
		// a new equip makes a new light. For four seconds after her cell changes, she draws or equips (Events.cpp), twice a second, her
		// drawn weapons' RE::Light lights missing from both lists and from the add queue are added back; nothing is walked the rest of
		// the time.
		std::atomic<int> gWeaponChecks{ 0 };
		// her last equip's base id from the event sink (any thread), and whether more than one came before the main thread looked
		std::atomic<RE::FormID> gHerEquip{ 0 };
		std::atomic<bool>       gHerEquips{ false };

		// only a weapon or a shield changes what hangs an enchantment light on her WEAPON / SHIELD node. Main thread
		[[nodiscard]] bool WeaponOrShield(RE::FormID a_base)
		{
			const auto* form = RE::TESForm::LookupByID(a_base);
			if (!form) {
				return false;
			}
			if (form->IsWeapon()) {
				return true;
			}
			const auto* armor = form->As<RE::TESObjectARMO>();
			return armor && armor->IsShield();
		}
		// the option-lights walk is wanted (NoteOptionsLook - any thread)
		std::atomic<bool> gOptionsLook{ true };
		constexpr int     kWeaponChecks = 8;

		// where her light stands in the scene now: in its plain list (its entry), in its shadow list, waiting in the add queue, or out
		enum class InScene
		{
			kOut,
			kPlain,
			kShadow,
			kQueued
		};

		[[nodiscard]] RE::ShadowSceneNode::LIGHT_CREATE_PARAMS ParamsOf(const RE::BSLight* a_entry);

		// a plain entry's registration is read here, under the lock, so the scene never frees the entry while it is read
		[[nodiscard]] InScene WhereIs(RE::ShadowSceneNode* a_ssn, const RE::NiLight* a_light, RE::ShadowSceneNode::LIGHT_CREATE_PARAMS& a_params)
		{
			const auto is = [a_light](const RE::NiPointer<RE::BSLight>& a_b) { return a_b && a_b->light.get() == a_light; };
			auto&      rt = a_ssn->GetRuntimeData();
			// other threads queue adds, and the scene moves them into its lists under this lock (its light pass 106335 and queue
			// processing 106336 take it first): held over every read, a light moving between them is never missed. It is let go before
			// the put-back, so an add queued in that short gap can still be doubled, as before this read
			const RE::BSSpinLockGuard guard(rt.lightQueueLock);
			if (const auto it = std::ranges::find_if(rt.activeLights, is); it != rt.activeLights.end()) {
				a_params = ParamsOf(it->get());
				return InScene::kPlain;
			}
			if (std::ranges::any_of(rt.activeShadowLights, is)) {
				return InScene::kShadow;
			}
			// RE::Light's own add, queued this frame: putting it back now would register it twice
			return std::ranges::any_of(rt.lightQueueAdd, is) ? InScene::kQueued : InScene::kOut;
		}

		// the five flags the scene was given for a plain light, read back off its entry (ShadowSceneNode::AddLight 106326 stores each
		// byte as given: dynamic, portal strict, land and water at +0x46-+0x62, never fades at +0x63, which CommonLib names lodFade -
		// Signatures 106326 +0x1D9 / +0x232); fov, falloff, near and depth bias reach only a shadow light, and a restricted node or
		// lens flare is not carried. A shadow entry is never read: Open Shaders' Promote makes shadow lights of plain ones
		[[nodiscard]] RE::ShadowSceneNode::LIGHT_CREATE_PARAMS ParamsOf(const RE::BSLight* a_entry)
		{
			RE::ShadowSceneNode::LIGHT_CREATE_PARAMS p{};
			p.dynamic = a_entry->dynamic;
			p.shadowLight = false;
			p.portalStrict = a_entry->portalStrict;
			p.affectLand = a_entry->affectLand;
			p.affectWater = a_entry->affectWater;
			p.neverFades = a_entry->lodFade;
			p.fov = RE::NI_TWO_PI;
			p.falloff = 1.0f;
			p.nearDistance = 5.0f;
			p.depthBias = 1.0f;
			return p;
		}

		// how each of her enchantment lights was registered, read while it was in the scene, so one put back is registered as
		// RE::Light registered it (its config's portal strict and the rest; RE::Light's own re-add, ReinitializeEnchantmentLights,
		// passes its config's values too). Kept by address with RE::Light's config id (the light's +0x138, which RE::Light writes);
		// the address is compared with the lights the walk just found, never read through. Main thread
		struct Registered
		{
			const RE::NiLight*                       light{ nullptr };
			std::uint32_t                            config{ 0 };
			RE::ShadowSceneNode::LIGHT_CREATE_PARAMS params{};
		};
		std::vector<Registered> gRegistered;

		void GiveBackDroppedWeaponLights(RE::ShadowSceneNode* a_ssn, bool a_timed)
		{
			constexpr std::uint32_t kEvery = 30;
			auto*                   player = RE::PlayerCharacter::GetSingleton();
			if (gFrame % kEvery != 0 || !player || gWeaponChecks.load(std::memory_order_relaxed) <= 0) {
				return;
			}
			// RE::Light culls these lights on sheathe: a weapon swapped while sheathed must not light the ground
			if (!player->AsActorState()->IsWeaponDrawn()) {
				gWeaponChecks.fetch_sub(1, std::memory_order_relaxed);
				return;
			}
			// a full walk times itself: this check inside it is not counted twice
			std::optional<LightKit::Cost::Pass> pass;
			if (a_timed) {
				pass.emplace(std::size_t{ 5 }, "option lights");
			}
			gWeaponChecks.fetch_sub(1, std::memory_order_relaxed);
			static std::vector<RE::NiPointLight*> mine;  // main thread; its storage kept between checks
			mine.clear();
			// the third-person skeleton only: RE::Light hangs the light on the third-person node whenever it finds one, so a light
			// under the hidden first-person body would come back as a second, misplaced light (the review of the fix)
			static const RE::BSFixedString kWeapon{ "WEAPON" }, kShield{ "SHIELD" };
			auto*                          root = player->Get3D(false);
			for (const auto* name : { &kWeapon, &kShield }) {
				if (auto* node = root ? root->GetObjectByName(*name) : nullptr) {
					RE::BSVisit::TraverseScenegraphLights(node, [](RE::NiPointLight* a_light) {
						if (IsEnchantLight(a_light)) {
							mine.push_back(a_light);
						}
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				}
			}
			// a light no longer under her weapon or shield is forgotten
			std::erase_if(gRegistered, [](const Registered& a_r) {
				return std::ranges::none_of(mine, [&a_r](const RE::NiPointLight* a_l) { return a_l == a_r.light; });
			});
			static std::uint32_t logged = 0;
			for (auto* light : mine) {
				// a light on its way to or from its native shadow (NativeShadows.cpp) is out of the scene for one update on purpose
				if (!light->parent || NativeShadowHolds(light)) {
					continue;
				}
				const std::uint32_t                      config = light->GetLightRuntimeData().unk138;
				auto                                     kept = std::ranges::find_if(gRegistered, [light](const Registered& a_r) { return a_r.light == light; });
				RE::ShadowSceneNode::LIGHT_CREATE_PARAMS read{};
				const auto                               where = WhereIs(a_ssn, light, read);
				// in the scene: its registration as it stands now is kept, whoever made it (an entry this put back itself holds the
				// values it was put back with, so reading it changes nothing; RE::Light's own re-add is read the next time)
				if (where == InScene::kPlain) {
					if (kept != gRegistered.end()) {
						*kept = { light, config, read };
					} else {
						gRegistered.push_back({ light, config, read });
					}
					continue;
				}
				if (where != InScene::kOut) {
					continue;
				}
				// as it was registered when it was read in the scene; never read (or another config at that address): the plain
				// registration with portals off, as this put it back before it read entries
				const bool known = kept != gRegistered.end() && kept->config == config;
				if (known ? a_ssn->AddLight(light, kept->params) != nullptr : LightKit::AddToScene(a_ssn, light, 1.0f, false) != nullptr) {
					gOptionsLook.store(true, std::memory_order_relaxed);  // the sheathed net and the switches see it too
					if (logged < 5) {
						++logged;
						SKSE::log::info("weapon lights: RE::Light's light on her weapon was out of the scene after a cell change, draw or equip - put back");
					}
				}
			}
		}

		// RE::Light culls an enchantment light on sheathe: a switch turned back on must not light a sheathed weapon
		bool MayGiveBack(const Held& a_held)
		{
			if (!a_held.enchant) {
				return true;
			}
			auto* ref = ReferenceOf(a_held.light);
			auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
			return actor && actor->AsActorState()->IsWeaponDrawn();
		}
	}

	std::size_t EnchantOptionOf(const RE::NiLight* a_light)
	{
		const auto* option = Find(gEnchant, a_light);
		return option ? *option : kNone;
	}

	Strength EnchantStrengthOf(const RE::NiLight* a_light)
	{
		const auto* kind = Find(gEnchantKind, a_light);
		return kind ? *kind : Strength::kNone;
	}

	const RE::NiColor* FleshHueOf(const RE::NiLight* a_light)
	{
		const auto* hue = Find(gFlesh, a_light);
		return hue ? *hue : nullptr;
	}

	RE::TESObjectREFR* ReferenceOf(RE::NiAVObject* a_obj)
	{
		for (auto* o = a_obj; o; o = o->parent) {
			if (auto* ref = o->GetUserData()) {
				return ref;
			}
		}
		return a_obj ? PlainRootOwner(a_obj) : nullptr;
	}

	void NotePlainRoot(const RE::NiAVObject* a_root, const RE::TESObjectREFR* a_ref)
	{
		const auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
		if (!a_root || !base) {
			return;
		}
		std::lock_guard l{ gPlainRootsLock };
		if (gPlainRoots.size() >= kPlainRootsPrune) {
			std::erase_if(gPlainRoots, [](const auto& a_kv) {
				return !StillOwns(RE::TESForm::LookupByID<RE::TESObjectREFR>(a_kv.second.ref), a_kv.second);
			});
		}
		gPlainRoots.insert_or_assign(a_root, PlainRoot{ a_ref->GetFormID(), base });
	}

	void ForgetPlainRoots(const RE::TESObjectREFR* a_ref)
	{
		if (!a_ref) {
			return;
		}
		const auto      id = a_ref->GetFormID();
		std::lock_guard l{ gPlainRootsLock };
		std::erase_if(gPlainRoots, [id](const auto& a_kv) { return a_kv.second.ref == id; });
	}

	bool HeldOutForOption(const RE::NiLight* a_light) { return gHeldSet.contains(a_light); }

	void WatchWeaponLights() { gWeaponChecks.store(kWeaponChecks, std::memory_order_relaxed); }

	void ForgetOptionLights(const GoneLights& a_gone)
	{
		std::erase_if(gHeldOut, [&](const Held& h) { return a_gone.contains(h.light); });
		std::erase_if(gHeldSet, [&](const RE::NiLight* l) { return a_gone.contains(l); });
		std::erase_if(gSheathedOut, [&](RE::NiLight* l) { return a_gone.contains(l); });
		std::erase_if(gKnown, [&](const auto& a_kv) { return a_gone.contains(a_kv.first); });
		// kept between walks now: a freed light's address must not keep its option or hue for a new light
		std::erase_if(gEnchant, [&](const auto& a_kv) { return a_gone.contains(a_kv.first); });
		std::erase_if(gEnchantKind, [&](const auto& a_kv) { return a_gone.contains(a_kv.first); });
		std::erase_if(gFlesh, [&](const auto& a_kv) { return a_gone.contains(a_kv.first); });
		std::erase_if(gRegistered, [&](const Registered& a_r) { return a_gone.contains(a_r.light); });
	}

	void ForgetWeaponRegistrations() { gRegistered.clear(); }

	void NoteOptionsLook() { gOptionsLook.store(true, std::memory_order_relaxed); }

	void NoteHerEquip(RE::FormID a_base)
	{
		if (gHerEquip.exchange(a_base, std::memory_order_relaxed) != 0) {
			gHerEquips.store(true, std::memory_order_relaxed);
		}
	}

	void UpdateOptionLights()
	{
		++gFrame;
		// her equip, judged here on the main thread: a weapon or shield (or several equips at once, any of which may be one) arms the look
		if (gHerEquip.load(std::memory_order_relaxed) != 0) {
			const auto base = gHerEquip.exchange(0, std::memory_order_relaxed);
			if (gHerEquips.exchange(false, std::memory_order_relaxed) || WeaponOrShield(base)) {
				WatchWeaponLights();
				gOptionsLook.store(true, std::memory_order_relaxed);
			}
		}
		auto& opts = Options();
		// a switch off holds its lights out as they come, so then the walk runs every frame: RE::Light hangs them in its own load hooks and
		// names none of them (its source, CommonLib's and SKSE's events searched). Otherwise only when something it depends on happened
		static std::uint32_t lastGen = ~0u;
		static bool          anyOff = false;
		if (const auto gen = SettingsGeneration(); gen != lastGen) {
			lastGen = gen;
			anyOff = AllLightsOff() || !EnchantedWeaponsOn() || AnyNatureOff();
			for (std::size_t i = 0; i < opts.size() && !anyOff; ++i) {
				anyOff = !OptionLit(i);
			}
			gOptionsLook = true;
		}
		if (!anyOff && !(gOptionsLook.load(std::memory_order_relaxed) && gOptionsLook.exchange(false))) {
			if (auto* ssn = LightKit::Scene()) {
				GiveBackDroppedWeaponLights(ssn, true);
			}
			return;
		}
		const LightKit::Cost::Pass pass{ 5, "option lights" };
		for (auto& o : opts) {
			o.lit = 0;
			o.heldOut = 0;
		}
		{
			const LightKit::Cost::Scope c{ 17, "option lights: enchantment walk" };
			FindEnchantLights();
		}
		// give back whatever belongs to a switch that is on again (what has unloaded is already forgotten: Keep.cpp)
		std::erase_if(gHeldOut, [](Held& h) {
			if (!OffFor(h.light, h.option, h.enchant)) {
				if (MayGiveBack(h)) {
					LightKit::ShowAgain(h.light);
				} else {
					// the switch came back on while the weapon is put away: without the net it fell out of every list and stayed
					// dark until the weapon was equipped again
					SheathOut(h.light);
				}
				gHeldSet.erase(h.light);
				return true;
			}
			return false;
		});
		GiveBackDrawn();
		auto* ssn = LightKit::Scene();
		if (!ssn) {
			return;
		}
		GiveBackDroppedWeaponLights(ssn, false);
		gTwinSeen.clear();
		const LightKit::Cost::Scope c{ 18, "option lights: scene walk" };
		// both lists: with Open Shaders' Promote or the Bottled shadow download a light sits in the shadow list, and a switch off must
		// reach it there too (Brightness.cpp walks both the same way)
		// a promoted light can sit in both lists: each is judged and counted once
		static std::unordered_set<RE::NiLight*> walked;
		walked.clear();
		const auto walk = [&opts](auto& a_list) {
			for (auto& bsLight : a_list) {
				if (!bsLight || !bsLight->light || !walked.insert(bsLight->light.get()).second) {
					continue;
				}
				auto* niLight = bsLight->light.get();
				TwinNet(niLight);
				SheathedNet(niLight);  // every RE::Light enchantment light, ours or not
				const auto opt = OptionOfLight(niLight);
				if (opt == kNone) {
					continue;
				}
				if (OffFor(niLight, opt, IsEnchantLight(niLight))) {
					// RE::Light unculls its enchantment light on each new equip, so one already held can come round again
					if (!niLight->GetAppCulled()) {
						niLight->SetAppCulled(true);
						HoldOut(niLight, opt, IsEnchantLight(niLight));
					}
				} else if (!niLight->GetAppCulled()) {
					++opts[opt].lit;
				}
			}
		};
		walk(ssn->GetRuntimeData().activeLights);
		walk(ssn->GetRuntimeData().activeShadowLights);
		for (const auto& h : gHeldOut) {
			if (h.option < opts.size()) {
				++opts[h.option].heldOut;
			}
		}
		// a light not seen for a few seconds has left the scene: what was worked out about it is let go
		constexpr std::uint32_t kForget = 300;
		static std::uint32_t    prunedAt = 0;
		if (gFrame - prunedAt > kForget) {
			prunedAt = gFrame;
			std::erase_if(gKnown, [](const auto& a_kv) { return gFrame - a_kv.second.frame > kForget; });
		}
	}

	LightList CullOptionLightsUnder(RE::NiAVObject* a_root, std::size_t& a_option)
	{
		LightList out;
		a_option = kNone;
		if (!a_root) {
			return out;
		}
		// done in the player update right after the object loaded (Hooks.cpp TakeMagicLoads): only the lights are touched here
		auto*      ref = ReferenceOf(a_root);
		const auto opt = ref ? OptionOf(ref->GetBaseObject()) : kNone;
		if (!Off(opt) && (opt == kNone || !AnyNatureOff() || NatureLightsOn(NatureIndexOf(ref->GetBaseObject())))) {
			return out;
		}
		a_option = opt;
		RE::BSVisit::TraverseScenegraphLights(a_root, [&out](RE::NiPointLight* a_light) {
			if (a_light && !a_light->GetAppCulled() && IsReLightLight(a_light)) {
				a_light->SetAppCulled(true);
				out.emplace_back(a_light);
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		return out;
	}

	void AdoptOptionLights(std::size_t a_option, const LightList& a_lights)
	{
		for (const auto& light : a_lights) {
			if (light->GetRefCount() <= 1) {
				continue;  // already gone from the game
			}
			auto*      niLight = light.get();
			const bool enchant = IsEnchantLight(niLight);
			if (OffFor(niLight, a_option, enchant)) {
				HoldOut(niLight, a_option, enchant);
			} else if (KeptOutByBudget(niLight)) {
				continue;  // a far caster's light: the budget gives it back when he comes near
			} else if (enchant && FullySheathed(niLight)) {
				SheathOut(niLight);  // the option walk may sleep: the net lights it on the draw
			} else {
				LightKit::ShowAgain(niLight);  // the switch went back on before the main thread came round
			}
		}
	}
}
