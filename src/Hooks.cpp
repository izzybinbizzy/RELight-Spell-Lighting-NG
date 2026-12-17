// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
// GPL-3.0-or-later; see LICENSE and the notice at the top of main.cpp.
//
// The hooks (main.cpp holds the order of work and the SKSE messages):
//   the spell-light call (up to four call sites, each before RE::Light's hook there): our hand lights made, the light
//                 budget ("Hand lights for");
//   3D loads      of projectiles, explosions and hazards: a switched-off option's light out before its first frame;
//   the player update: the per-frame passes in their order - kept lights swept, the switches, held lights,
//                 body lights, Brightness, the fading module, the ground twins;
//   effect updates and cell animations: the fading module's other two places.
//
// THREADS: every list of game lights here (and in Options.cpp, HandLights.cpp, Held.cpp) is filled and emptied on the
// main thread only. The hooks that may run on the game's loader and job threads (the spell-light call, a 3D load) read
// the settings (atomics) and the caster's plain state (position, follower), touch only the light itself (put it
// out, so it never shows a frame it should not) and hand the bookkeeping to the main thread as an SKSE task that holds the
// light until then - so no lock is held across a frame, and none is needed. The spell-light call also reads the names up
// the light's node chain (which hand it is); that leans on the actor's 3D not being reparented or freed while the game makes
// a light on it.

#ifndef WIN32_LEAN_AND_MEAN
#	define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#	define NOMINMAX  // the build defines it too (xmake.lua)
#endif
#include "Fade.h"
#include "GroundConfig.h"
#include "NoteRing.h"
#include "Plugin.h"
#include "HandMerge.h"

#include <Windows.h>  // VirtualQuery, GetModuleHandleExW: whose code a VR call site's call leads into

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
	// every spell light the game made through the hooked call sites, so the passes below can find it again. Main thread only. Plain
	// pointers: Keep.cpp holds each light, and ForgetSpellLights drops it here before it is freed
	std::unordered_set<RE::NiLight*> gMagicLights;

	// the light a spell-light hook made, found again on the main thread under the reference it was made for (by its form id), from the
	// node it was hung at (by name) - so no task of ours holds a light or a caster: one the game let go before the task ran, or of a
	// world a save load replaced, is simply not there (the audit's RL8). Both views of an actor are looked at
	[[nodiscard]] RE::NiPointer<RE::NiLight> FindMadeLight(RE::FormID a_owner, const std::string& a_node, const RE::NiLight* a_made)
	{
		auto*                      ref = a_owner ? RE::TESForm::LookupByID<RE::TESObjectREFR>(a_owner) : nullptr;
		RE::NiPointer<RE::NiLight> found;
		const auto                 search = [&](RE::NiAVObject* a_from) {
			RE::BSVisit::TraverseScenegraphLights(a_from, [&](RE::NiPointLight* a_light) {
				if (a_light != a_made) {
					return RE::BSVisit::BSVisitControl::kContinue;
				}
				found.reset(a_light);
				return RE::BSVisit::BSVisitControl::kStop;
			});
		};
		for (const bool firstPerson : { false, true }) {
			auto* root = ref && !found ? ref->Get3D(firstPerson) : nullptr;
			if (!root) {
				continue;
			}
			// the named node first; a name two nodes share (each hand art's AttachLight) can lead to the other one, so then the whole tree
			if (auto* from = !a_node.empty() ? root->GetObjectByName(RE::BSFixedString(a_node.c_str())) : nullptr) {
				search(from);
			}
			if (!found) {
				search(root);
			}
		}
		return found;
	}

	// "Hand lights for - Everyone nearby": every other caster's casting light, its caster, and whether it is kept out now - out
	// while the caster is far, back when near, out again when far (Illuminated's ApplyHandBudget). Main thread only; plain
	// pointers, dropped by ForgetSpellLights
	struct BudgetLight
	{
		RE::FormID caster{ 0 };
		bool       out{ false };
	};
	std::unordered_map<RE::NiLight*, BudgetLight> gBudgetLights;
	constexpr int                                 kEveryoneNearby = 1;  // the Hand lights for choice (Menu.cpp kWho)
	// a far caster's light made on any thread, kept out until its task writes gBudgetLights (a twin must not light it before)
	std::mutex                       gBudgetPendingLock;
	std::unordered_set<RE::NiLight*> gBudgetPending;

	// main thread: the caster now, by the id it had when its light was made (the light goes when its caster's 3D does)
	[[nodiscard]] const RE::Actor* CasterOf(const BudgetLight& a_b) { return RE::TESForm::LookupByID<RE::Actor>(a_b.caster); }

	// on the main thread only (an SKSE task from the hook below): a new spell light goes into our lists. The last
	// reference to a light is only ever dropped on the main thread (here, or in Keep.cpp's sweep)
	void NoteMagicLight(const RE::NiPointer<RE::NiLight>& a_light, const std::string& a_handKey, bool a_ours, Pulse::Kind a_kind,
		Plugin::Dressed a_dressed, int a_nature)
	{
		if (!a_light || a_light->GetRefCount() <= 1) {
			return;  // the game let go of it before the main thread came round: nothing to note (freed right here)
		}
		Plugin::KeepLight(a_light.get());
		gMagicLights.insert(a_light.get());
		if (!a_handKey.empty()) {
			Plugin::NoteHandLight(a_light.get(), a_handKey, a_nature);
		}
		// a hand light of ours, a spray light RE::Light made from our config, and the light of a beam or breath
		// projectile our data names (RE::Light lights it; Streams.cpp) are ours for the sliders
		if (a_ours) {
			Plugin::RememberLight(a_light.get(), a_handKey.empty() ? nullptr : Plugin::HandFxOf(a_handKey), a_kind, !a_handKey.empty(),
				a_dressed, a_handKey.empty() ? Plugin::kNone : Plugin::HandOptionOf(a_handKey));
		}
	}

	// "Hand lights for" (Illuminated's light budget for big fights, ported): this is the call that makes a casting light, ours
	// or RE::Light's - a caster the setting leaves out gets none, except under "Everyone nearby" (made, kept out until near)
	[[nodiscard]] bool LeftOutCaster(const RE::TESObjectREFR* a_ref)
	{
		const auto* actor = a_ref ? a_ref->As<RE::Actor>() : nullptr;
		return actor && Plugin::LeftOutByBudget(actor);  // the one budget rule, for held lights too (Held.cpp)
	}

	// "Everyone nearby" only: every other caster's light is made and followed, kept out while the caster is far
	[[nodiscard]] bool NearbyBudget() { return !Plugin::PerformanceMode() && Plugin::HandLightsFor() == kEveryoneNearby; }

	// main thread, before the switches: each caster asked once a frame; a light whose caster came near is lit again here (a
	// switched-off one goes out again in UpdateOptionLights), one whose caster is far goes out
	void UpdateBudgetLights()
	{
		if (gBudgetLights.empty()) {
			return;
		}
		const LightKit::Cost::Pass                                 pass{ 4, "budget lights" };
		static std::unordered_map<RE::FormID, std::optional<bool>> leftOut;  // main thread; its storage kept between frames
		leftOut.clear();
		for (auto& [light, b] : gBudgetLights) {
			const auto [it, added] = leftOut.try_emplace(b.caster);
			if (added) {
				if (const auto* actor = CasterOf(b)) {
					it->second = Plugin::LeftOutByBudget(actor);
				}
			}
			if (!it->second) {
				continue;  // its caster not found: left as it is
			}
			if (*it->second) {
				light->SetAppCulled(true);
			} else if (b.out && !Plugin::HeldOutForOption(light) && !Plugin::HandLightHeldOut(light)) {
				light->SetAppCulled(false);
			}
			b.out = *it->second;
		}
	}

	// main thread, after the switches: a light a switch gave back stays out while its caster is far
	void HoldBudgetLightsOut()
	{
		if (gBudgetLights.empty()) {
			return;
		}
		const LightKit::Cost::Pass pass{ 6, "budget held out" };
		for (const auto& [light, b] : gBudgetLights) {
			if (b.out) {
				light->SetAppCulled(true);
			}
		}
	}

	using MagicLightFn = RE::NiPointLight*(RE::TESObjectLIGH*, RE::TESObjectREFR*, RE::NiNode*, bool, bool, bool);

	// a node named for the billboard it is (the shock hand art's BillboardHelperHACK): it turns with the view
	[[nodiscard]] bool IsBillboard(const RE::NiAVObject* a_node)
	{
		const char* name = a_node ? a_node->name.c_str() : nullptr;
		return name && std::string_view(name).contains("Billboard");
	}

	// On Community Shaders a hand light sits out from the palm, where Illuminated's does. Only the fresh light's own fields are
	// written (this runs on loader and job threads). It is measured from the node the light hangs on, an AttachLight inside the hand
	// art or the magic node itself; a billboard counts as if it did not turn (OffTheBillboard); VR's hand frame is unmeasured.
	void OutOfThePalm(RE::NiPointLight* a_light, const RE::NiNode* a_node)
	{
		if (!a_light || !a_node || !Plugin::InverseSquare() || REL::Module::IsVR()) {
			return;
		}
		const RE::NiNode* holder = a_light->parent ? a_light->parent : a_node;
		RE::NiTransform   chain;
		for (const RE::NiAVObject* at = holder; at; at = at->parent) {
			const std::string_view name(at->name.c_str());
			if (name.contains("L MagicNode") || name.contains("R MagicNode")) {
				a_light->local.translate = chain.Invert() * LightKit::kHandPoint;
				a_light->world.translate = holder->world * a_light->local.translate;
				return;
			}
			auto step = at->local;
			if (IsBillboard(at)) {
				step.rotate = {};
			}
			chain = step * chain;
		}
	}

	// main thread: a casting light whose node hangs under a billboard swings round the hand with the view and lights nothing in first
	// person, where one under a plain AttachLight does. Its node goes one step up, beside the billboard, where the other hand arts keep
	// theirs; it draws nothing, so the art looks the same
	void OffTheBillboard(const RE::NiLight* a_light)
	{
		RE::NiNode* holder = a_light ? a_light->parent : nullptr;
		RE::NiNode* billboard = holder ? holder->parent : nullptr;
		RE::NiNode* art = billboard ? billboard->parent : nullptr;
		if (!art || !IsBillboard(billboard)) {
			return;
		}
		const RE::NiPointer<RE::NiNode> keep(holder);
		auto                            still = billboard->local;
		still.rotate = {};
		billboard->DetachChild(holder);
		holder->local = still * holder->local;
		art->AttachChild(holder, false);
		RE::NiUpdateData update{};
		holder->Update(update);
	}

	// a light of ours at her hand or staff besides her casting lights: the ground twin and the held lights (Held.cpp)
	[[nodiscard]] bool HerOwnLight(RE::NiPointLight* a_light)
	{
		const char* name = a_light->name.c_str();
		if (!name) {
			return false;
		}
		const std::string_view n{ name };
		return n == Plugin::Ground::kLightName || n == "RSAHeld";
	}

	// a spell light for the spell carrier (HandMerge.h): its kind by the reference it hangs under. Ours are RE::Light's lights ("RL"),
	// the lights this plugin names ("RSA..." rows, held and body lights) and the ground twin; one of ours under no reference lies on the ground
	[[nodiscard]] std::uint32_t SpellKindOf(RE::NiPointLight* a_light)
	{
		const char*            name = a_light->name.c_str();
		const std::string_view n{ name ? name : "" };
		const bool             ours = Plugin::IsReLightLight(a_light) || n.starts_with("RSA") || n == Plugin::Ground::kLightName;
		auto*                  owner = Plugin::ReferenceOf(a_light);
		if (!owner) {
			return ours ? HandMerge::kGround : 0;
		}
		return HandMerge::KindByOwner(a_light, owner, ours);
	}

	// a body glow of ours that the shader mod casts itself (BodyLights.cpp ShadowFor)
	[[nodiscard]] bool CastGlow(RE::NiPointLight* a_light)
	{
		const char* name = a_light->name.c_str();
		return name && std::string_view(name) == "RSABody" && Plugin::ShadowSystem();
	}

	// a light the scene holds as a shadow light casts its own shadow (Community Shaders' system draws it): the carrier leaves it. Asked
	// only for her own hand and spell lights while the carrier looks at them, under the scene's light lock (main thread)
	bool CastsOwn(RE::NiPointLight* a_light)
	{
		auto* scene = LightKit::Scene();
		if (!scene || !a_light) {
			return false;
		}
		auto&                     lists = scene->GetRuntimeData();
		const RE::BSSpinLockGuard guard(lists.lightQueueLock);
		return std::ranges::any_of(lists.activeShadowLights, [a_light](const RE::NiPointer<RE::BSLight>& a_bs) { return a_bs && a_bs->light.get() == a_light; });
	}

	// on Community Shaders RE::Light's own three kinds are cast natively (NativeShadows.cpp): the carrier leaves every light of theirs of
	// those kinds, cast or not, as it leaves a light that casts its own
	bool CastsOwnOrNative(RE::NiPointLight* a_light)
	{
		return CastsOwn(a_light) || (Plugin::IsReLightLight(a_light) && Plugin::NativeShadowKind(SpellKindOf(a_light)));
	}

	// main thread, each frame, after every writer of her lights: her hand and staff lights cast their shadow through lights of our
	// own: Dynamic, one shadow that moves with her arms, or Anchored, one that holds its shape (HandMerge.h)
	void PlaceHerShadow()
	{
		static constexpr HandMerge::Mod mod{ .name = "RELightSpellLightingNGShadowLight", .ours = HerOwnLight, .mark = Plugin::Ground::Mark, .spellKind = SpellKindOf };
		const bool                      off = Plugin::AllLightsOff();
		HandMerge::gAnchored.store(Plugin::HandShadowsAnchored(), std::memory_order_relaxed);
		HandMerge::gInverseSquare.store(Plugin::InverseSquare(), std::memory_order_relaxed);
		if (Plugin::ShadowSystem()) {
			// the shader mod's own shadow system casts what our lights hand it as shadow lights (MakeMagicLight's twin, Held.cpp,
			// BodyLights.cpp, Rows.cpp) and RE::Light's own explosions, ground and enchanted lights (NativeShadows.cpp); the carrier takes
			// only a light that casts none of its own, judged by the scene's own list - a plain record's cast, one made before its twin, a
			// refused registration - and joins those side by side (both hands, both sprays), the one way the menu shows here (Dynamic)
			static constexpr HandMerge::Mod byShaders{ .name = "RELightSpellLightingNGShadowLight", .ours = HerOwnLight, .mark = Plugin::Ground::Mark, .spellKind = SpellKindOf, .castsOwn = CastsOwnOrNative, .castByShaders = true };
			Plugin::PlaceNativeShadow(!off, off ? 0 : Plugin::SpellShadowKinds(), SpellKindOf);
			HandMerge::gAnchored.store(false, std::memory_order_relaxed);
			HandMerge::Carry(byShaders, Plugin::HandAndStaffShadows() && !off, off ? 0 : Plugin::SpellShadowKinds());
			return;
		}
		if (Plugin::NativeShadowPending()) {
			Plugin::PlaceNativeShadow(false, 0, nullptr);  // its system was switched off since: what it still holds goes back to plain
		}
		HandMerge::Carry(mod, Plugin::HandAndStaffShadows() && !off, off ? 0 : Plugin::SpellShadowKinds());
	}

	// what the spell-light hook knew about a light it made: an address and ids only, never a held object
	struct MadeNote
	{
		RE::NiLight*    address{ nullptr };
		RE::FormID      owner{ 0 };
		std::string     node;
		std::string     key;
		bool            ours{ false };
		RE::FormID      budgetCaster{ 0 };
		bool            distant{ false };
		Pulse::Kind     kind{ Pulse::Kind::kNone };
		Plugin::Dressed dressed{};
		bool            pending{ false };
		bool            isHand{ false };
		bool            left{ false };
		int             waited{ 0 };  // player updates it has waited for its owner's stored 3D (SettleWaitingMade)
	};

	// a light made before its owner's 3D was stored (a background load: the hook ran on a loader thread), waiting for that store,
	// which TakeMagicLoads sees. Main thread; at most kMadeWaiting, the oldest let go first
	std::vector<MadeNote> gMadeWaiting;
	constexpr std::size_t kMadeWaiting = 64;

	// its hold on the light budget ends: taken, or let go unfound
	void EndPending(const MadeNote& a_note)
	{
		if (a_note.pending) {
			std::lock_guard lock(gBudgetPendingLock);
			gBudgetPending.erase(a_note.address);
		}
	}

	// main thread: the light found under its owner and noted with its budget; false while it is not there
	bool TakeMadeLight(const MadeNote& a_note)
	{
		RE::NiPointer<RE::NiLight> light;
		LightKit::Guarded("spell light task", [&]() {
			light = FindMadeLight(a_note.owner, a_note.node, a_note.address);
			if (!light) {
				return;
			}
			if (a_note.isHand) {
				OffTheBillboard(light.get());
			}
			auto*     caster = a_note.isHand ? RE::TESForm::LookupByID<RE::Actor>(a_note.owner) : nullptr;
			const int nature = caster ? Plugin::NatureOfHand(caster, a_note.left) : -1;
			NoteMagicLight(light, a_note.key, a_note.ours, a_note.key.empty() ? Pulse::Kind::kNone : a_note.kind, a_note.dressed, nature);
			if (a_note.budgetCaster != 0 && gMagicLights.contains(light.get())) {
				gBudgetLights[light.get()] = { a_note.budgetCaster, a_note.distant };
			}
		});
		return light != nullptr;
	}

	// the owner is there and its 3D is not stored yet: a background load the game stores later on the main thread
	[[nodiscard]] bool OwnerNotStored(RE::FormID a_owner)
	{
		auto* ref = a_owner ? RE::TESForm::LookupByID<RE::TESObjectREFR>(a_owner) : nullptr;
		return ref && !ref->Get3D(false) && !ref->Get3D(true);
	}

	// main thread: a made light's note, taken now, kept until its owner's 3D is stored, or let go
	void SettleMadeLight(MadeNote a_note)
	{
		if (TakeMadeLight(a_note)) {
			EndPending(a_note);
			return;
		}
		if (!OwnerNotStored(a_note.owner)) {
			EndPending(a_note);  // the game let it go before this ran, or its world went with a save load: nothing to note
			return;
		}
		// the place is made here, not each frame: waiting notes whose owner is gone or stored meanwhile settle first
		std::erase_if(gMadeWaiting, [](const MadeNote& a_waiting) {
			if (OwnerNotStored(a_waiting.owner)) {
				return false;
			}
			TakeMadeLight(a_waiting);
			EndPending(a_waiting);
			return true;
		});
		if (gMadeWaiting.size() >= kMadeWaiting) {
			EndPending(gMadeWaiting.front());
			gMadeWaiting.erase(gMadeWaiting.begin());
		}
		gMadeWaiting.push_back(std::move(a_note));
	}

	// player update, only while a note waits: a character's queued store is announced by nothing (TakeMagicLoads sees only magic
	// objects), so each note looks again for its owner's stored 3D, taken once it is there, let go after kStoreWaitsMade updates
	void SettleWaitingMade()
	{
		if (gMadeWaiting.empty()) {
			return;
		}
		constexpr int kStoreWaitsMade = 30;
		std::erase_if(gMadeWaiting, [](MadeNote& a_waiting) {
			if (OwnerNotStored(a_waiting.owner)) {
				if (++a_waiting.waited < kStoreWaitsMade) {
					return false;
				}
			} else {
				TakeMadeLight(a_waiting);
			}
			EndPending(a_waiting);
			return true;
		});
	}

	// TakeMagicLoads: this owner's 3D is stored now (or never will be): its waiting notes are taken or let go
	void SettleWaitingFor(RE::FormID a_owner, bool a_stored)
	{
		std::erase_if(gMadeWaiting, [a_owner, a_stored](const MadeNote& a_waiting) {
			if (a_waiting.owner != a_owner) {
				return false;
			}
			if (a_stored) {
				TakeMadeLight(a_waiting);
			}
			EndPending(a_waiting);
			return true;
		});
	}

	// the hand a spell's light hangs at, read off the first magic node or hand above it (it may hang on a node inside the hand art, its
	// AttachLight): true for the left, nothing when there is none
	[[nodiscard]] std::optional<bool> LeftHandOf(const RE::NiAVObject* a_node)
	{
		for (const RE::NiAVObject* up = a_node; up; up = up->parent) {
			const std::string_view name = up->name.c_str() ? up->name.c_str() : "";
			if (name.contains("L MagicNode") || name.contains("L Hand")) {
				return true;
			}
			if (name.contains("R MagicNode") || name.contains("R Hand")) {
				return false;
			}
		}
		return std::nullopt;
	}

	// the spell-light call, at every hooked site; a_next is what that site called before us (the game's function, or another
	// plugin's hook - RE::Light's)
	RE::NiPointLight* MakeMagicLight(const REL::Relocation<MagicLightFn>& a_next, RE::TESObjectLIGH* a_light, RE::TESObjectREFR* a_ref,
		RE::NiNode* a_node, bool a_forceDynamic, bool a_useLightRadius, bool a_affectRequesterOnly)
	{
		const bool distant = LeftOutCaster(a_ref);
		const bool nearby = NearbyBudget();
		if (distant && !nearby) {
			return nullptr;
		}
		const RE::FormID budgetCaster = nearby && a_ref && a_ref->As<RE::Actor>() && !a_ref->IsPlayerRef() ? a_ref->GetFormID() : 0;
		// our hand lights are made with the game's own function and never reach RE::Light, which would switch off
		// a casting light it has no config for (an in-memory record can have none)
		// the records' lock before the hand lookup, held through the record's read: a menu change writes the hand table and the
		// records under it, so one cast takes its hand and its record from the same change (taken in the writer's order: this lock,
		// then the hand table's own)
		std::shared_lock    writing{ Plugin::RecordsWriting() };
		const Plugin::Hand* hand = Plugin::HandOfLight(a_light);
		// a cast that read our record in the moment a menu change took it back: it goes on with the record its effect has now, or with no
		// light when the effect has none
		if (!hand) {
			if (const auto now = Plugin::RecordAfterSwitch(a_light, a_ref, LeftHandOf(a_node))) {
				a_light = *now;
				if (!a_light) {
					return nullptr;
				}
				hand = Plugin::HandOfLight(a_light);
			}
		}
		if (!hand) {
			writing.unlock();
		}
		RE::NiPointLight* made = nullptr;
		Plugin::Dressed   dressed{};  // what a hand light's dress wrote: its Brightness bases (the task carries them)
		if (hand) {
			// her shadow: on Community Shaders her cast is made from the record's shadow twin, so the game adds her casting light as a
			// shadow light and Community Shaders' own shadow system casts it (every other caster wears the plain record); elsewhere a
			// light of our own carries her hand lights (HandMerge.h, the player update). The record is read at the cast: a change of the
			// switch takes hold at her next cast
			// the record is read whole under the lock taken above (ApplyHandLights writes under it, held alone)
			auto* record = a_ref && a_ref->IsPlayerRef() && Plugin::HerShadowsByShaders() ? Plugin::ShadowTwinOf(a_light) : a_light;
			made = netimmerse_cast<RE::NiPointLight*>(record->GenDynamic(a_ref, a_node, a_forceDynamic, a_useLightRadius, a_affectRequesterOnly));
			writing.unlock();
			dressed = Plugin::DressHandLight(made, *hand);  // only writes the fresh light's own fields
			OutOfThePalm(made, a_node);
		} else if (Plugin::IsOurLight(a_light)) {
			// 2.3: a spray's / bolt's raised copy, or a beam record's other users' plain copy (Streams.cpp) - the game's own
			// function too, so RE::Light set to switch off game lights it has no config for never switches these off
			made = netimmerse_cast<RE::NiPointLight*>(
				a_light->GenDynamic(a_ref, a_node, a_forceDynamic, a_useLightRadius, a_affectRequesterOnly));
			Plugin::DressStreamLight(made, a_light);
		} else {
			made = a_next(a_light, a_ref, a_node, a_forceDynamic, a_useLightRadius, a_affectRequesterOnly);
		}
		// ⚠ the Lightning Bolt freeze (found with Truman, by switching hooks off one at a time): this hook
		// also runs on the game's loader and job threads. It used to keep the light in our lists right here and, every
		// 64th light, let go of lights nothing else held - so a light could be FREED on a loader thread while the game's
		// threads walked the scene. RE::Light's own hook keeps nothing (it marks the light and returns); ours now hands
		// the light to the main thread (an SKSE task, Truman's route for main-thread work), where every list of ours is
		// filled and emptied. The task holds nothing: it finds the light again under its owner (FindMadeLight), or waits for the
		// owner's stored 3D (TakeMagicLoads) when a background load has not stored it yet.
		if (made) {
			LightKit::Guarded("spell light", [&]() {
				const bool ours = hand || Plugin::IsSprayLight(a_light) || Plugin::IsStreamObject(a_ref);
				if (distant) {
					made->SetAppCulled(true);
				}
				if (auto* tasks = SKSE::GetTaskInterface()) {
					// the spell in the hand now, when its light is made - a spell swapped before the task runs is not this light's
					const bool left = LeftHandOf(a_node).value_or(false);
					const auto kind = hand && a_ref ? LightKit::PulseKindOfHand(a_ref->As<RE::Actor>(), left) : Pulse::Kind::kNone;
					const bool pending = budgetCaster != 0 && distant;
					if (pending) {
						std::lock_guard lock(gBudgetPendingLock);
						gBudgetPending.insert(made);
					}
					// nothing held: the light's address (never read through until FindMadeLight finds it live), its owner's form id and
					// the name of the node it hangs at; the main thread finds it again under that owner and reads the hand's spell (its
					// nature kind) off the caster it looks up - or waits for the owner's stored 3D (SettleMadeLight)
					MadeNote note{ .address = made,
						.owner = a_ref ? a_ref->GetFormID() : 0,
						.node = a_node && a_node->name.c_str() ? a_node->name.c_str() : "",
						.key = hand ? hand->key : std::string{},
						.ours = ours,
						.budgetCaster = budgetCaster,
						.distant = distant,
						.kind = kind,
						.dressed = dressed,
						.pending = pending,
						.isHand = hand != nullptr,
						.left = left };
					tasks->AddTask([note = std::move(note)]() mutable {
						LightKit::Guarded("spell light settle", [&]() { SettleMadeLight(std::move(note)); });
					});
				}
			});
		}
		return made;
	}

	// one per call site, so each site goes on to the function IT called before (another plugin may have hooked one alone)
	template <std::size_t I>
	struct MagicLight
	{
		static RE::NiPointLight* thunk(RE::TESObjectLIGH* a_light, RE::TESObjectREFR* a_ref, RE::NiNode* a_node,
			bool a_forceDynamic, bool a_useLightRadius, bool a_affectRequesterOnly)
		{
			return MakeMagicLight(func, a_light, a_ref, a_node, a_forceDynamic, a_useLightRadius, a_affectRequesterOnly);
		}
		static inline REL::Relocation<MagicLightFn> func;
	};

	// the projectiles, explosions and hazards whose 3D came in since the last player update: only their ids, noted on the game's
	// loader threads (no task, no hold on the reference there - the 720 rule), read on the main thread by TakeMagicLoads
	enum class LoadKind : std::uint8_t
	{
		kProjectile,
		kExplosion,
		kHazard
	};
	// form id << 8 | kind + 1 (never 0); no lock and no allocation on the loader threads (the plugin framework 7a, Threads)
	NoteRing<256> gMagicLoads;
	// how each kind's 3D comes in: [kind][background load][on the main thread], read through devbench (inspect kind=relight
	// "magicLoadWays"). A synchronous load stores its 3D inside Load3D on its caller's thread (TESObjectREFR::Load3D 19727 +0x21C);
	// if it never runs off the main thread, the game's main-thread store sites can take the place of the ring
	std::array<std::atomic<std::uint32_t>, 12> gLoadWays{};
	std::atomic<std::uint32_t>                 gMainThread{ 0 };

	template <class T>
	struct Load3D
	{
		static RE::NiAVObject* thunk(T* a_this, bool a_backgroundLoading)
		{
			auto* root = func(a_this, a_backgroundLoading);
			if (root) {
				LightKit::Guarded("3D load", [a_this, a_backgroundLoading]() {
					constexpr LoadKind kind = std::is_same_v<T, RE::Hazard>    ? LoadKind::kHazard :
					                          std::is_same_v<T, RE::Explosion> ? LoadKind::kExplosion :
					                                                             LoadKind::kProjectile;
					const bool         main = ::GetCurrentThreadId() == gMainThread.load(std::memory_order_relaxed);
					gLoadWays[static_cast<std::size_t>(kind) * 4 + (a_backgroundLoading ? 2 : 0) + (main ? 1 : 0)].fetch_add(1, std::memory_order_relaxed);
					gMagicLoads.Note((static_cast<std::uint64_t>(a_this->GetFormID()) << 8) | (static_cast<std::uint64_t>(kind) + 1));
				});
			}
			return root;
		}
		// and out: a light kept for it stays in the scene until the sweep lets go, and no other moment announces its end. Its own vtable's
		// slot, which RefSet3D's write on the plain reference's never reaches. Flags only, any thread
		static void SetThunk(T* a_this, RE::NiAVObject* a_object, bool a_queue3DTasks)
		{
			const bool had = a_this->Is3DLoaded();
			set(a_this, a_object, a_queue3DTasks);
			if (!a_object && had) {
				Plugin::NoteSweep(Plugin::SweepWhy::kMagicDrop);
				if constexpr (std::is_same_v<T, RE::Hazard> || std::is_same_v<T, RE::Explosion>) {
					Plugin::ForgetPlainRoots(a_this);
				}
			}
		}
		static inline REL::Relocation<decltype(thunk)>    func;
		static inline REL::Relocation<decltype(SetThunk)> set;
		static void                                       Install()
		{
			REL::Relocation<std::uintptr_t> vtbl{ T::VTABLE[0] };
			func = vtbl.write_vfunc(0x6A, thunk);
			set = vtbl.write_vfunc(0x6C, SetThunk);
		}
	};

	// a background load returns its 3D before the game stores it on the main thread (13005 / 13015): its note waits this many player
	// updates for the stored 3D, then is let go
	constexpr int kStoreWaits = 30;

	struct MagicLoad
	{
		RE::FormID id{ 0 };
		LoadKind   kind{ LoadKind::kProjectile };
		int        waited{ 0 };
	};
	// main thread: noted, its 3D not stored yet (TakeMagicLoads); the old game's let go at a load (DropWaitingLoads)
	std::vector<MagicLoad> gLoadsWaiting;

	// the noted kind still names this reference: a temporary reference's form id can pass to another object between two updates
	[[nodiscard]] bool StillOfKind(RE::TESObjectREFR* a_ref, LoadKind a_kind)
	{
		switch (a_kind) {
		case LoadKind::kHazard:
			return a_ref->As<RE::Hazard>() != nullptr;
		case LoadKind::kExplosion:
			return a_ref->As<RE::Explosion>() != nullptr;
		default:
			return a_ref->As<RE::Projectile>() != nullptr;
		}
	}

	// a reference's magic kind, for the loaded cells' walk after a lost note; none for anything else
	[[nodiscard]] std::optional<LoadKind> KindOf(RE::TESObjectREFR* a_ref)
	{
		if (!a_ref) {
			return std::nullopt;
		}
		if (a_ref->As<RE::Hazard>()) {
			return LoadKind::kHazard;
		}
		if (a_ref->As<RE::Explosion>()) {
			return LoadKind::kExplosion;
		}
		if (a_ref->As<RE::Projectile>()) {
			return LoadKind::kProjectile;
		}
		return std::nullopt;
	}

	// main thread, the player update: each magic object noted by Load3D, read off its reference now. One gone already needs nothing;
	// a switched-off option's RE::Light light may have shown for the frame between
	void TakeMagicLoads()
	{
		if (!gMagicLoads.Armed() && gLoadsWaiting.empty()) {
			return;
		}
		static std::vector<MagicLoad> loads;  // main thread; its storage kept between frames
		loads.clear();
		loads.swap(gLoadsWaiting);
		const bool lost = gMagicLoads.Drain([](std::uint64_t a_note) {
			loads.push_back({ static_cast<RE::FormID>(a_note >> 8), static_cast<LoadKind>((a_note & 0xFF) - 1), 0 });
		});
		if (lost) {
			// more loads in one frame than the ring holds: a lost hazard's or explosion's plain root has no owner but the one noted
			// here, and a lost projectile no row, so every magic object of the loaded cells is taken as noted (one walk, only on a
			// loss; a row, cloud or cull already made is not made twice)
			if (auto* tes = RE::TES::GetSingleton()) {
				std::unordered_set<RE::FormID> noted;
				for (const auto& load : loads) {
					noted.insert(load.id);
				}
				tes->ForEachReference([&noted](RE::TESObjectREFR* a_ref) {
					// a projectile with no 3D yet is taken too: a lost note is mostly a background load whose 3D is stored a few updates on
					if (const auto kind = KindOf(a_ref); kind && noted.insert(a_ref->GetFormID()).second) {
						loads.push_back({ a_ref->GetFormID(), *kind, 0 });
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
			}
			Plugin::NoteOptionsLook();
			static bool told = false;
			if (!told) {
				told = true;
				SKSE::log::warn("magic loads: more 3D loads in one frame than the note ring holds; the loaded cells' magic objects are read instead");
			}
		}
		const LightKit::Cost::Pass pass{ 3, "magic loads" };
		for (const auto& [id, kind, waited] : loads) {
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
			if (!ref || !StillOfKind(ref, kind)) {
				SettleWaitingFor(id, false);
				continue;
			}
			auto* root = ref->Get3D();
			if (!root) {
				if (waited < kStoreWaits) {
					gLoadsWaiting.push_back({ id, kind, waited + 1 });
				} else {
					SettleWaitingFor(id, false);
				}
				continue;
			}
			// the lights its spell-light hook made before this store are noted now
			SettleWaitingFor(id, true);
			if (kind != LoadKind::kProjectile) {
				// before the cull asks: a plain NiNode root (Frost's and Storms' walls) is stored with no reference on its tree
				Plugin::NotePlainRoot(root, ref);
			}
			std::size_t option = Plugin::kNone;
			if (auto culled = Plugin::CullOptionLightsUnder(root, option); !culled.empty()) {
				Plugin::AdoptOptionLights(option, culled);
			}
			Plugin::NoteSweep(Plugin::SweepWhy::kMagicObject);
			if (kind == LoadKind::kHazard) {
				Plugin::NoteOptionsLook();  // RE::Light may have hung a twin light on it (Options.cpp TwinNet)
			}
			if (kind == LoadKind::kProjectile) {
				Plugin::QueueRow(ref);  // a bolt / spray / cone our data lights: its row of lights (Rows.cpp)
			}
		}
		loads.clear();
	}

	struct PlayerUpdate
	{
		static void thunk(RE::PlayerCharacter* a_this, float a_delta)
		{
			// her hand lights darkened for the shadow carriers (HandMerge::Carry) back to their own values before anything of this
			// frame reads or writes them
			if (!HandMerge::gWritten.empty()) {
				LightKit::Guarded("her shadow, taken back", []() { HandMerge::TakeBack(); });
			}
			func(a_this, a_delta);
			LightKit::Guarded("player update", [a_delta]() {
				// each pass times itself after its own early return (LightKit::Cost::Pass)
				// first: every list forgets the lights that left the game since the last frame, and they are freed
				Plugin::SweepKeptLights();
				Plugin::TakeBodyNotes();  // the bodies that came or went on the game's loader threads (Events.cpp)
				TakeMagicLoads();         // the projectiles, explosions and hazards that loaded on those threads
				SettleWaitingMade();      // spell lights made before their character's 3D was stored, while any wait
				UpdateBudgetLights();
				Plugin::UpdateOptionLights();
				HoldBudgetLightsOut();
				Plugin::UpdateHeldLights();
				Plugin::UpdateBodyLights();  // the body glow while casting (BodyLights.cpp)
				Plugin::TickSheathedGlow();  // the Flame Thrall's glow while put away, only after a note (SheathedGlow.cpp)
				Plugin::UpdateRows();        // the rows of lights along bolts, sprays and cones (Rows.cpp)
				// RE::Light has already written this frame's fades (its update runs inside `func` above): the sliders next, then
				// the fading module as the final pass, on what the sliders wrote (each fade it writes is reported back -
				// Brightness.cpp's NoteFadeWrite)
				Plugin::UpdateBrightness(a_delta);
				Fade::UpdateHands(a_delta);
				Plugin::TickGroundLights();    // off Community Shaders the hand lights' twins copy this frame's numbers (GroundLights.cpp)
				PlaceHerShadow();              // last: her hand and staff lights as every pass above left them
				Plugin::TickBurningBanners();  // a banner the game said started or stopped burning (BurningBanners.cpp)
				LightKit::Cost::FrameEnd();
			});
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// the fading module's other two places: right after each enchantment effect's update (RE::Light rewrites a flickering
	// enchantment light's fade there) and after the cell's light animations - this frame's numbers again
	template <class T>
	struct EffectUpdate
	{
		static void thunk(T* a_this)
		{
			func(a_this);
			// every effect in the loaded world comes through here: nothing of the fading module's to do is the common case
			if (!Fade::EffectsWanted()) {
				return;
			}
			LightKit::Guarded("effect update", [a_this]() {
				Fade::AfterReferenceEffect(a_this, std::is_same_v<T, RE::ModelReferenceEffect>);  // an art model, not a shader's actor
			});
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static void                                    Install()
		{
			func = REL::Relocation<std::uintptr_t>(T::VTABLE[0]).write_vfunc(0x3B, thunk);  // ReferenceEffect::UpdatePosition
		}
	};

	// an art starting on anything (Light Placer's Init way - powerof3, GPL-3.0, used with his permission): the body lights hear of
	// it (BodyLights.cpp), and a shader's start asks for the option walk - RE::Light hangs an enchantment light there. Flags only
	template <class T>
	struct ArtInit
	{
		// the game acts on what Init returns, though CommonLib declares it void: a thunk that loses it drops the effect
		static bool thunk(T* a_this)
		{
			const bool started = func(a_this);
			Plugin::NoteSweep(Plugin::SweepWhy::kArtInit);
			Plugin::NoteArtStarted();
			if constexpr (std::is_same_v<T, RE::ShaderReferenceEffect>) {
				Plugin::NoteOptionsLook();
			}
			return started;
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static void                                    Install()
		{
			func = REL::Relocation<std::uintptr_t>(T::VTABLE[0]).write_vfunc(0x36, thunk);  // ReferenceEffect::Init
		}
	};

	// every art leaving the game's list passes this call (a finished one the same frame, the exe's 41463; a shader one in a
	// temporary-effects clear is never marked finished): the body lights look again, so between looks they read only live art. Flags only
	template <class T>
	struct ArtDetach
	{
		static void thunk(T* a_this)
		{
			// a light of ours under the art is let go of: while we hold it the scene keeps it too
			Plugin::NoteSweep(Plugin::SweepWhy::kArtDetach);
			if constexpr (std::is_same_v<T, RE::ShaderReferenceEffect>) {
				// the fading module puts a dimmed glow back while the effect is whole, and keeps no note of it past here
				LightKit::Guarded("fading: effect shader detach", [a_this]() { Fade::BeforeShaderDetach(a_this); });
			}
			Plugin::NoteArtStarted();
			func(a_this);
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static void                                    Install()
		{
			func = REL::Relocation<std::uintptr_t>(T::VTABLE[0]).write_vfunc(0x27, thunk);  // BSTempEffect::Detach
		}
	};

	// only a reference RE::Light lights for us (its base one of our options) or a weapon (its enchantment light) brings or ends a light of
	// ours: the scenery streaming in and out at rest must not wake the sliders' walk
	[[nodiscard]] bool MayCarryOurLight(RE::TESObjectREFR* a_ref) noexcept
	{
		// a game hook: nothing may leave it, and a lookup that fails wakes the walk as before
		try {
			const auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
			return base && (base->IsWeapon() || Plugin::OptionOf(base) != Plugin::kNone);
		} catch (...) {
			return true;
		}
	}

	// a plain reference's 3D in, where RE::Light hangs its light: the game's load event names no reference placed by a script. Flags only, any thread
	struct RefLoad3D
	{
		static RE::NiAVObject* thunk(RE::TESObjectREFR* a_this, bool a_backgroundLoading)
		{
			auto* root = func(a_this, a_backgroundLoading);
			if (MayCarryOurLight(a_this)) {
				Plugin::NoteSweep(Plugin::SweepWhy::kRefLoad);
			}
			return root;
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static void                                    Install()
		{
			func = REL::Relocation<std::uintptr_t>(RE::TESObjectREFR::VTABLE[0]).write_vfunc(0x6A, thunk);
		}
	};

	// and out: lights hung on it leave with it. Flags only, any thread
	struct RefSet3D
	{
		static void thunk(RE::TESObjectREFR* a_this, RE::NiAVObject* a_object, bool a_queue3DTasks)
		{
			// most "no body" sets land on a reference that had none: the one cheap read comes before the base lookup
			const bool had = a_this->Is3DLoaded();
			func(a_this, a_object, a_queue3DTasks);
			if (!a_object && had && MayCarryOurLight(a_this)) {
				Plugin::NoteSweep(Plugin::SweepWhy::kRefDrop);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static void                                    Install()
		{
			func = REL::Relocation<std::uintptr_t>(RE::TESObjectREFR::VTABLE[0]).write_vfunc(0x6C, thunk);
		}
	};

	struct CellAnimations
	{
		static void thunk(RE::TESObjectCELL* a_cell)
		{
			func(a_cell);
			// every loaded cell comes through here: nothing to write again is the common case
			if (!Fade::ReapplyWanted()) {
				return;
			}
			// this frame's fading numbers again for every hand's lights, without advancing any timer
			LightKit::Guarded("cell animations", []() {
				const LightKit::Cost::Scope c{ 16, "cell animations" };
				Fade::ReapplyAll();
			});
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static void                                    Install()
		{
			if (REL::Module::IsVR()) {
				// as Illuminated's VR build: this call's place in VR was never read, so nothing is written there
				SKSE::log::info("VR: cell animations not hooked; fading lights may show their full strength for part of a frame");
				return;
			}
			REL::Relocation<std::uintptr_t> site{ RELOCATION_ID(18458, 18889), 0x52 };
			if (!LightKit::IsCallAt(site.address())) {
				SKSE::log::warn(
					"cell animations: the expected call is not there (another plugin rewrote it?); fading lights may "
					"show their full strength for part of a frame");
				return;
			}
			func = SKSE::GetTrampoline().write_call<5>(site.address(), thunk);
		}
	};

	void InstallCallSites()
	{
		auto& trampoline = SKSE::GetTrampoline();
		// Skyrim VR's own addresses for the first three: the VR Address Library has no id for these functions (read off its
		// 0.282.0 file), so they are given as VR offsets - read off ReLight VR 4 (Nexus 193734, RE::Light built for VR), which
		// hooks these same calls in VR
		std::vector<REL::Relocation<std::uintptr_t>> sites{
			REL::Relocation<std::uintptr_t>{ REL::VariantID(33603, 34381, 0x54FAB0), REL::VariantOffset(0xAC, 0xE2, 0xAC) },
			REL::Relocation<std::uintptr_t>{ REL::VariantID(33391, 34151, 0x547A70), REL::VariantOffset(0x86, 0xCD, 0x86) },
			REL::Relocation<std::uintptr_t>{ REL::VariantID(42965, 44222, 0x7790E0), REL::VariantOffset(0x58, 0x36D, 0x58) }
		};
		if (REL::Module::IsAE()) {
			sites.emplace_back(RELOCATION_ID(33403, 34185), 0x407);
		}
		constexpr std::array thunks{ &MagicLight<0>::thunk, &MagicLight<1>::thunk, &MagicLight<2>::thunk, &MagicLight<3>::thunk };
		const std::array     nexts{ &MagicLight<0>::func, &MagicLight<1>::func, &MagicLight<2>::func, &MagicLight<3>::func };
		const auto           game = REL::Relocation<std::uintptr_t>{ RELOCATION_ID(17208, 17610) }.address();
		// SE / AE: a site's place is the Address Library's, so the call there is the spell-light call (the game's, or another
		// plugin's hook of it). VR: the places were read off another mod, never off the game here - a site is written only when
		// its call leads to the game's own function or to RE::Light's hook of it (through the jump an SKSE trampoline slot
		// holds), so a wrong address is left alone instead of patched
		const auto known = [&](std::uintptr_t a_site) {
			if (!LightKit::IsCallAt(a_site)) {
				return false;
			}
			if (!REL::Module::IsVR()) {
				return true;
			}
			std::int32_t rel = 0;
			std::memcpy(&rel, reinterpret_cast<const void*>(a_site + 1), sizeof(rel));
			auto to = a_site + 5 + static_cast<std::uintptr_t>(static_cast<std::intptr_t>(rel));
			if (to == game) {
				return true;
			}
			constexpr std::array<std::uint8_t, 6> kJump{ 0xFF, 0x25, 0, 0, 0, 0 };  // jmp [rip+0], then the hook's address
			MEMORY_BASIC_INFORMATION              mem{};
			if (VirtualQuery(reinterpret_cast<LPCVOID>(to), &mem, sizeof(mem)) == 0 || mem.State != MEM_COMMIT ||
				(mem.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) == 0 || (mem.Protect & PAGE_GUARD) != 0 ||
				to + kJump.size() + sizeof(to) > reinterpret_cast<std::uintptr_t>(mem.BaseAddress) + mem.RegionSize ||
				std::memcmp(reinterpret_cast<const void*>(to), kJump.data(), kJump.size()) != 0) {
				return false;
			}
			std::memcpy(&to, reinterpret_cast<const void*>(to + kJump.size()), sizeof(to));
			HMODULE owner = nullptr;
			return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					   reinterpret_cast<LPCWSTR>(to), &owner) != 0 &&
			       owner == GetModuleHandleW(L"ReLight.dll");
		};
		std::size_t hooked = 0, toGame = 0;
		for (std::size_t i = 0; i < sites.size() && i < thunks.size(); ++i) {
			const auto& target = sites[i];
			if (!known(target.address())) {
				SKSE::log::warn(
					"spell lights: call site {} of {} (game offset {:X}) is not the call it should be (another plugin rewrote it, or "
					"its address is off); left alone - those spells keep their own light handling",
					i + 1, sites.size(), target.address() - REL::Module::get().base());
				continue;
			}
			// trampoline sites: 4 (the spell-light call sites; the fourth exists on AE only)
			const auto old = trampoline.write_call<5>(target.address(), thunks[i]);
			*nexts[i] = old;
			++hooked;
			toGame += old == game ? 1 : 0;
		}
		// a site that still leads to the game's own function has no RE::Light hook there
		if (hooked == 0) {
			SKSE::log::warn("spell lights: no call site hooked - Hand lights for does not reach spell lights");
		} else {
			SKSE::log::info(
				"spell lights: {} of {} call sites hooked, after every plugin loaded; {} led to the game's own function, {} to "
				"another plugin's hook (RE::Light's)",
				hooked, sites.size(), toGame, hooked - toGame);
		}
	}

	void InstallLoadHooks()
	{
		Load3D<RE::MissileProjectile>::Install();
		Load3D<RE::ArrowProjectile>::Install();
		Load3D<RE::GrenadeProjectile>::Install();
		Load3D<RE::BeamProjectile>::Install();
		Load3D<RE::FlameProjectile>::Install();
		Load3D<RE::ConeProjectile>::Install();
		Load3D<RE::BarrierProjectile>::Install();
		Load3D<RE::Explosion>::Install();
		Load3D<RE::Hazard>::Install();
		RefLoad3D::Install();
		RefSet3D::Install();
		REL::Relocation<std::uintptr_t> vtbl{ RE::PlayerCharacter::VTABLE[0] };
		PlayerUpdate::func = vtbl.write_vfunc(REL::Relocate(0xAD, 0xAD, 0xAF), PlayerUpdate::thunk);  // Actor::Update (CommonLib's Actor.cpp)
		HandMerge::gBodyGlow = CastGlow;
		HandMerge::Install();
		EffectUpdate<RE::ShaderReferenceEffect>::Install();
		EffectUpdate<RE::ModelReferenceEffect>::Install();
		ArtInit<RE::ShaderReferenceEffect>::Install();
		ArtInit<RE::ModelReferenceEffect>::Install();
		ArtDetach<RE::ShaderReferenceEffect>::Install();
		ArtDetach<RE::ModelReferenceEffect>::Install();
		Fade::ShaderDetachHooked();  // the fading module keeps a glow by address only once every shader effect's end passes our hook
		CellAnimations::Install();
		SKSE::log::info(
			"projectile, explosion and hazard loads, the player update, effect updates and cell animations hooked after every "
			"plugin loaded");
	}
}

namespace Plugin
{
	void InstallSpellLightHooks() { InstallCallSites(); }
	void InstallLateHooks()
	{
		gMainThread.store(::GetCurrentThreadId(), std::memory_order_relaxed);  // data load runs on the main thread
		InstallLoadHooks();
	}

	void DropWaitingLoads()
	{
		// what still waits for a stored 3D names the old game's forms (an id passes to new objects) and lights: each made light's
		// hold on the light budget ends with its note, so a new light at a reused address is never held out by an old one
		for (const auto& note : gMadeWaiting) {
			EndPending(note);
		}
		gMadeWaiting.clear();
		gLoadsWaiting.clear();
	}

	std::array<std::uint32_t, 12> MagicLoadWays()
	{
		std::array<std::uint32_t, 12> out{};
		for (std::size_t i = 0; i < out.size(); ++i) {
			out[i] = gLoadWays[i].load(std::memory_order_relaxed);
		}
		return out;
	}
}

bool Plugin::WantedDark(RE::NiLight* a_light)
{
	// the main thread's lists (GroundLights.cpp asks from the player update)
	return HeldOutForOption(a_light) || HandLightHeldOut(a_light) || KeptOutByBudget(a_light);
}

bool Plugin::KeptOutByBudget(RE::NiLight* a_light)
{
	// asked live: a task between two player updates must not read the last frame's flag for a caster who has moved since
	const auto it = gBudgetLights.find(a_light);
	if (it == gBudgetLights.end()) {
		std::lock_guard lock(gBudgetPendingLock);
		return gBudgetPending.contains(a_light);
	}
	const auto* actor = CasterOf(it->second);
	return actor ? LeftOutByBudget(actor) : it->second.out;
}

bool Plugin::BudgetByDistance() { return NearbyBudget(); }

bool Plugin::LeftOutByBudget(const RE::Actor* a_actor)
{
	// Performance: the player and followers at most
	const int who = PerformanceMode() ? (std::max)(HandLightsFor(), 2) : HandLightsFor();
	if (!who || !a_actor || a_actor->IsPlayerRef()) {
		return false;
	}
	if (who == kEveryoneNearby) {
		const float nearby = gNearby.load(std::memory_order_relaxed);  // "about forty paces" - [Lights] NearbyDistance
		const auto* player = RE::PlayerCharacter::GetSingleton();
		return !player || a_actor->GetPosition().GetSquaredDistance(player->GetPosition()) > nearby * nearby;
	}
	return who == 3 || !a_actor->IsPlayerTeammate();
}

void Plugin::ForgetSpellLights(const GoneLights& a_gone)
{
	std::erase_if(gMagicLights, [&](const RE::NiLight* a_l) { return a_gone.contains(a_l); });
	std::erase_if(gBudgetLights, [&](const auto& a_kv) { return a_gone.contains(a_kv.first); });
	ForgetOptionLights(a_gone);
}
