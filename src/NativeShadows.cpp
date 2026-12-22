// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
// GPL-3.0-or-later; see LICENSE.txt and the notice at the top of main.cpp.
//
// RE::Light's own lights cast their shadow through Community Shaders. Explosions, fire or frost left on the ground and enchanted
// weapons are lit by RE::Light from our configs, through its own ShadowSceneNode::AddLight call, with no shadow. On Community
// Shaders the one of a ticked kind that lights her most is taken off the scene and added again as a shadow light, so Community
// Shaders' own shadow system casts it; no helper light of ours is made for these kinds. The scene leaves a light dark when it is
// added the same update its removal was queued (LightKit.h TakeOff), so each change of form takes two player updates: off, then
// on in its new form. RE::Light leaves alone a light it finds in either of the scene's lists (its LightManager.cpp reinitialize
// passes), and the weapon give-back passes over a light this holds (Options.cpp). Main thread: called from the player update.

#include "Plugin.h"

#include "HandMerge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace Plugin
{
	namespace
	{
		enum class Step : std::uint8_t
		{
			kNone,
			kToShadow,  // taken off the scene this update: added back as a shadow light on the next
			kShadow,    // in the scene as a shadow light: Community Shaders casts it
			kToPlain    // taken off the scene this update: added back as RE::Light registered it on the next
		};

		struct Native
		{
			RE::NiPointer<RE::NiPointLight>          light;
			RE::ShadowSceneNode::LIGHT_CREATE_PARAMS plain{};      // RE::Light's registration, read off its entry: given back
			std::uint8_t                             unk060{ 0 };  // what RE::Light wrote on its entry (1 candle, 2 chandelier)
			Step                                     step{ Step::kNone };
			std::uint32_t                            since{ 0 };        // the update it reached its step
			std::uint32_t                            tries{ 0 };        // plain put-backs the scene refused so far
			const RE::BSLight*                       filed{ nullptr };  // its shadow entry, by address only: LightKit::Rooms has it
		};

		// its shadow entry is no longer this one's to file again
		void ForgetFiled(Native& a_n)
		{
			if (const auto* filed = std::exchange(a_n.filed, nullptr)) {
				LightKit::Rooms::Forget(filed);
			}
		}

		Native        gCast;     // the light cast now, or on its way there
		Native        gLeaving;  // the light it took over from, on its way back to plain
		std::uint32_t gUpdate{ 0 };

		// a loading screen ended (the sink notes it on its own thread): the next update settles every move in flight before anything else
		// (SettleAfterLoadingScreen), so no light of the old scene is ever added back to the new one
		std::atomic<std::uint32_t> gLoadsSeen{ 0 };
		std::uint32_t              gLoadsDone{ 0 };
		// a save is loading over this game: nothing moves until it did (DropNativeShadow), did not (RestoreNativeShadow) or its screen closed
		bool gLoading{ false };
		// ... a screen that was open before the save began says nothing of it as it closes
		std::atomic<std::uint32_t> gScreensOpened{ 0 };
		std::uint32_t              gOpenedAtHold{ 0 };

		// the lights the scene refused as shadow lights, by address only (never read), each with its update: passed over for kRefusedWait
		// updates, so a full shadow list never takes the same lights off the scene again and again. The oldest gives its place
		constexpr std::uint32_t kRefusedWait = 300;
		struct Refused
		{
			const RE::NiLight* light{ nullptr };
			std::uint32_t      at{ 0 };
		};
		std::array<Refused, 8> gRefused{};
		std::size_t            gRefusedNext{ 0 };

		[[nodiscard]] bool RefusedLately(const RE::NiLight* a_light)
		{
			return std::ranges::any_of(gRefused, [a_light](const Refused& a_r) { return a_r.light == a_light && gUpdate - a_r.at < kRefusedWait; });
		}
		// a plain put-back the scene refused is asked again each update, this many times, before the light is left to RE::Light's own
		// re-add at its next cell change
		constexpr std::uint32_t kPlainTries = 30;

		// a cast light keeps its shadow at least this long before another takes over, so two lights of one strength never trade the
		// shadow every update; another takes over only when it lights her clearly more (the margin of HandMerge's spell pick)
		constexpr std::uint32_t kHold = 30;
		constexpr float         kTakesOver = HandMerge::Detail::kStickier;

		enum class Where : std::uint8_t
		{
			kOut,
			kPlain,
			kShadow,
			kQueued,
			kLeaving  // still in the scene's removal queue: its entry goes at the scene's next pass
		};

		// where the scene holds a light, read under the scene's light lock (other threads queue adds; the scene moves them under it); for a
		// plain entry its registration and RE::Light's mark are read back with it (the five flags AddLight stores on the entry, as
		// Options.cpp ParamsOf reads them)
		[[nodiscard]] Where Find(RE::ShadowSceneNode* a_scene, const RE::NiLight* a_light, Native* a_read = nullptr)
		{
			const auto                is = [a_light](const RE::NiPointer<RE::BSLight>& a_b) { return a_b && a_b->light.get() == a_light; };
			auto&                     rt = a_scene->GetRuntimeData();
			const RE::BSSpinLockGuard guard(rt.lightQueueLock);
			// a removal not yet carried out leaves the old entry in a list: it is neither a light someone put back nor one to add again
			if (std::ranges::any_of(rt.lightQueueRemove, is)) {
				return Where::kLeaving;
			}
			if (const auto it = std::ranges::find_if(rt.activeLights, is); it != rt.activeLights.end()) {
				if (a_read) {
					const auto* entry = it->get();
					auto&       p = a_read->plain;
					p = {};
					p.dynamic = entry->dynamic;
					p.portalStrict = entry->portalStrict;
					p.affectLand = entry->affectLand;
					p.affectWater = entry->affectWater;
					p.neverFades = entry->lodFade;
					p.fov = RE::NI_TWO_PI;
					p.falloff = 1.0f;
					p.nearDistance = 5.0f;
					p.depthBias = 1.0f;
					a_read->unk060 = entry->unk060;
				}
				return Where::kPlain;
			}
			if (std::ranges::any_of(rt.activeShadowLights, is)) {
				return Where::kShadow;
			}
			return std::ranges::any_of(rt.lightQueueAdd, is) ? Where::kQueued : Where::kOut;
		}

		// her body stands this far above the point her distance is measured to
		constexpr float kHerHeight = 128.0f;
		// the light cast now counts as reaching her this much farther than it does, so a flicker at the edge of its reach ends no shadow
		constexpr float kCastStays = 1.5f;

		// how much a light lights her: its fade times its reach squared over its distance squared (as HandMerge's spell pick), 0 where its
		// drawn reach (times a_slack) ends before her, or culled
		[[nodiscard]] float Score(RE::NiPointLight* a_light, const RE::NiPoint3& a_her, float a_slack = 1.0f)
		{
			if (!a_light || a_light->GetAppCulled()) {
				return 0.0f;
			}
			const auto&     rt = a_light->GetLightRuntimeData();
			const float     away = a_light->world.translate.GetSquaredDistance(a_her);
			constexpr float kReach = HandMerge::Detail::kSpellReach;
			constexpr float kNearest = HandMerge::Detail::kNearest;
			if (rt.fade <= 0.0f || rt.radius.x <= 0.0f) {
				return 0.0f;
			}
			const float reach = (std::min)(kReach, HandMerge::Detail::ReachOf(a_light) * a_slack + kHerHeight);
			if (away > reach * reach) {
				return 0.0f;
			}
			return rt.fade * rt.radius.x * rt.radius.x / (std::max)(away, kNearest * kNearest);
		}

		// the first half of a move: off the scene by its NiLight (the engine's own removal)
		void TakeOffNow(RE::ShadowSceneNode* a_scene, Native& a_n, Step a_step)
		{
			// a shadow light through LightKit's: filed again this frame, it waits in the add queue too and would come back
			if (const auto held = LightKit::HeldByScene(a_n.filed); held && held->light.get() == a_n.light.get()) {
				LightKit::TakeOff(a_scene, held);
			} else {
				a_scene->RemoveLight(a_n.light.get());
			}
			ForgetFiled(a_n);
			a_n.step = a_step;
			a_n.since = gUpdate;
		}

		// the second half, an update later: back in its new form - unless someone put it back meanwhile (RE::Light after a cell change)
		// or it left its node (its explosion or hazard ended, its weapon went); then it is only let go
		void PutBack(RE::ShadowSceneNode* a_scene, Native& a_n)
		{
			if (a_n.since == gUpdate) {
				return;
			}
			auto* light = a_n.light.get();
			// held from the look to the mark on the new entry, so RE::Light can neither add the same light in between nor meet the entry
			// unmarked: AddLight takes this very lock first (Signatures 106326 +0x94), and the thread that holds it takes it again
			const RE::BSSpinLockGuard guard(a_scene->GetRuntimeData().lightQueueLock);
			const auto                where = light && light->parent ? Find(a_scene, light) : Where::kOut;
			if (where == Where::kLeaving) {
				return;  // its removal is not carried out yet: added on a later update
			}
			if (!light || !light->parent || where != Where::kOut) {
				a_n = {};
				return;
			}
			const bool toShadow = a_n.step == Step::kToShadow;
			auto       params = a_n.plain;
			if (toShadow) {
				params.shadowLight = true;
				params.dynamic = true;
				params.restrictedNode = nullptr;
			}
			auto* entry = a_scene->AddLight(light, params);
			// the scene refused the shadow light (no room left among the shadow lights): RE::Light's own registration again, so the light
			// still lights, and the light is passed over a while (gRefused) before it is asked for again
			if (!entry && toShadow) {
				gRefused[gRefusedNext] = { light, gUpdate };
				gRefusedNext = (gRefusedNext + 1) % gRefused.size();
				a_n.step = Step::kToPlain;
				entry = a_scene->AddLight(light, a_n.plain);
			}
			// a plain put-back the scene refused: asked again on the next updates, so a light still on its node is never left dark by us
			if (!entry && a_n.step == Step::kToPlain && ++a_n.tries < kPlainTries) {
				return;
			}
			if (entry) {
				entry->unk060 = a_n.unk060;
			}
			if (a_n.step == Step::kToShadow && entry) {
				LightKit::Rooms::Keep(entry, light->world.translate);
				a_n.filed = entry;
				a_n.step = Step::kShadow;
				a_n.since = gUpdate;
			} else {
				a_n = {};
			}
		}

		// the cast light goes back to plain (when the leaving slot is free; else it stays a shadow light one more update)
		void LetGo(RE::ShadowSceneNode* a_scene)
		{
			if (gCast.step == Step::kNone) {
				return;
			}
			if (gCast.step == Step::kToShadow) {
				// still off the scene: its plain form comes back on the next update instead, from here while the leaving slot is taken
				gCast.step = Step::kToPlain;
				if (gLeaving.step != Step::kNone) {
					return;
				}
			} else if (gLeaving.step != Step::kNone) {
				return;
			} else if (gCast.step == Step::kShadow) {
				TakeOffNow(a_scene, gCast, Step::kToPlain);
			}
			gLeaving = std::move(gCast);
			gCast = {};
		}

		// a loading screen took every light out of the scene's lists: one that came through it with her (her weapon's, its node still in her
		// world) goes back to plain unless the scene has it, one of the old scene is let go
		void SettleAfterLoadingScreen(RE::ShadowSceneNode* a_scene, const RE::NiAVObject* a_body)
		{
			const auto top = [](const RE::NiAVObject* a_node) {
				while (a_node && a_node->parent) {
					a_node = a_node->parent;
				}
				return a_node;
			};
			for (auto* one : { &gCast, &gLeaving }) {
				if (one->step == Step::kNone) {
					continue;
				}
				if (!one->light || !one->light->parent || !a_body || top(one->light.get()) != top(a_body)) {
					ForgetFiled(*one);
					*one = {};
					continue;
				}
				if (one->step == Step::kShadow) {
					// a save that did not load leaves the scene's lists as they were
					if (const auto where = Find(a_scene, one->light.get()); where != Where::kOut && where != Where::kPlain) {
						continue;
					}
				}
				ForgetFiled(*one);
				one->step = Step::kToPlain;
				one->since = gUpdate;
				one->tries = 0;
			}
		}

		// a loading screen that closed since the last look is settled first, whoever looks: the player update, or a save about to load
		void SettleClosedScreens(RE::ShadowSceneNode* a_scene, const RE::NiAVObject* a_body)
		{
			if (const auto loads = gLoadsSeen.load(std::memory_order_acquire); loads != gLoadsDone) {
				if (gLoading && gScreensOpened.load(std::memory_order_acquire) == gOpenedAtHold) {
					return;  // an older screen's: settled once the save has loaded or not
				}
				gLoadsDone = loads;
				gLoading = false;
				SettleAfterLoadingScreen(a_scene, a_body);
			}
		}
	}

	bool NativeShadowHolds(const RE::NiLight* a_light) noexcept
	{
		return a_light && (gCast.light.get() == a_light || gLeaving.light.get() == a_light);
	}

	bool NativeShadowPending() noexcept { return gCast.step != Step::kNone || gLeaving.step != Step::kNone; }

	void PlaceNativeShadow(bool a_on, std::uint32_t a_kinds, std::uint32_t (*a_kindOf)(RE::NiPointLight*))
	{
		auto* scene = LightKit::Scene();
		if (!scene) {
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* body = player ? player->Get3D(false) : nullptr;
		SettleClosedScreens(scene, body);
		if (gLoading) {
			return;
		}
		++gUpdate;
		const std::uint32_t kinds = a_kinds & (HandMerge::kExplosions | HandMerge::kGround | HandMerge::kEnchanted);
		// read only while the carrier reads (HandMerge.h Carry): her hands out, or a fight - sheathed and out of combat nothing near her
		// is read, and a light cast natively goes back to plain
		const auto* state = player ? player->AsActorState() : nullptr;
		const bool  armed = (state && state->GetWeaponState() != RE::WEAPON_STATE::kSheathed) || (player && player->IsInCombat());
		const bool  on = a_on && kinds != 0 && a_kindOf && body && armed;
		// on its way to a shadow it is no longer to have (her hands put away, its kind switched off): plain again instead
		if (gCast.step == Step::kToShadow && (!on || (a_kindOf(gCast.light.get()) & kinds) == 0)) {
			gCast.step = Step::kToPlain;
		}
		if (gLeaving.step == Step::kToPlain || gLeaving.step == Step::kToShadow) {
			PutBack(scene, gLeaving);
		}
		if (gCast.step == Step::kToShadow || gCast.step == Step::kToPlain) {
			PutBack(scene, gCast);
		}
		// a cast light the game or RE::Light took off the scene (its explosion ended, a cell change): nothing of ours is left to give back
		if (gCast.step == Step::kShadow && (!gCast.light->parent || Find(scene, gCast.light.get()) == Where::kOut)) {
			ForgetFiled(gCast);
			gCast = {};
		}
		if (!on) {
			LetGo(scene);
			return;
		}
		const auto her = body->world.translate;
		// every plain light of RE::Light's that lights her at all, each held by its own reference from inside the scene's lock (a retiring
		// explosion cannot free one before it is judged); their kinds are asked after the walk, outside the lock (the owner lookup walks
		// the light's parents), strongest first, and the strongest of a ticked kind wins however many stronger lights of other kinds there
		// are. The list keeps its room between updates (main thread only), so a busy scene allocates once; its references are let go as
		// soon as the choice is made
		struct Seen
		{
			RE::NiPointer<RE::NiPointLight> light;
			float                           score{ 0.0f };
		};
		static std::vector<Seen> seen;
		seen.clear();
		{
			auto&                     rt = scene->GetRuntimeData();
			const RE::BSSpinLockGuard guard(rt.lightQueueLock);
			for (const auto& bs : rt.activeLights) {
				auto* light = bs ? netimmerse_cast<RE::NiPointLight*>(bs->light.get()) : nullptr;
				if (!light || !IsReLightLight(light) || NativeShadowHolds(light) || RefusedLately(light)) {
					continue;
				}
				if (const float score = Score(light, her); score > 0.0f) {
					seen.push_back({ RE::NiPointer<RE::NiPointLight>(light), score });
				}
			}
		}
		std::ranges::sort(seen, std::ranges::greater{}, &Seen::score);
		// the winner with RE::Light's registration read off its entry: one already on its way out of the scene is passed over for the next,
		// so the light cast now never gives up its shadow for nothing
		Native next;
		float  bestScore = 0.0f;
		for (const auto& one : seen) {
			if ((a_kindOf(one.light.get()) & kinds) != 0 && Find(scene, one.light.get(), &next) == Where::kPlain) {
				next.light = one.light;
				bestScore = one.score;
				break;
			}
		}
		// the winner held by its own reference, the rest let go now: no light that left the scene is kept past this look
		seen.clear();
		// the cast light's own kind switched off (the Shadows page changed): back to plain at once
		const bool  castKindOn = gCast.step != Step::kShadow || (a_kindOf(gCast.light.get()) & kinds) != 0;
		const float castScore = gCast.step == Step::kShadow ? Score(gCast.light.get(), her, kCastStays) : 0.0f;
		if (gCast.step == Step::kShadow && (castScore <= 0.0f || !castKindOn)) {
			LetGo(scene);
			return;
		}
		if (!next.light || gCast.step == Step::kToShadow || gCast.step == Step::kToPlain || gLeaving.step != Step::kNone) {
			return;
		}
		if (gCast.step == Step::kShadow && (gUpdate - gCast.since < kHold || bestScore <= castScore * kTakesOver)) {
			return;
		}
		LetGo(scene);
		gCast = std::move(next);
		TakeOffNow(scene, gCast, Step::kToShadow);
	}

	void NoteLoadingScreen(bool a_opened) noexcept { (a_opened ? gScreensOpened : gLoadsSeen).fetch_add(1, std::memory_order_release); }

	void HoldNativeShadowForLoad()
	{
		// a save is loading over this game: a light cast now stays in the scene and stays ours, and one off the scene this update waits,
		// to see whether the load goes through (DropNativeShadow) or leaves this game standing (RestoreNativeShadow). A screen closed before
		// this save is settled now: left for the next update, it would end this save's hold
		if (auto* scene = LightKit::Scene()) {
			auto* player = RE::PlayerCharacter::GetSingleton();
			SettleClosedScreens(scene, player ? player->Get3D(false) : nullptr);
		}
		gLoading = true;
		gOpenedAtHold = gScreensOpened.load(std::memory_order_acquire);
		for (auto* one : { &gCast, &gLeaving }) {
			if (one->step == Step::kToShadow) {
				one->step = Step::kToPlain;
			}
		}
	}

	void RestoreNativeShadow()
	{
		// the save did not load: each light still off the scene goes back as RE::Light registered it, now or on the next updates, and one
		// cast now goes on as it was
		gLoading = false;
		auto* scene = LightKit::Scene();
		if (!scene) {
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		SettleClosedScreens(scene, player ? player->Get3D(false) : nullptr);
		++gUpdate;
		for (auto* one : { &gCast, &gLeaving }) {
			if (one->step == Step::kToPlain) {
				PutBack(scene, *one);
			}
		}
	}

	void DropNativeShadow()
	{
		// a load, or a loading screen with the shadow system switched off, takes every light out of the scene's lists: nothing is given back,
		// the next updates choose again
		gLoading = false;
		gLoadsDone = gLoadsSeen.load(std::memory_order_acquire);
		ForgetFiled(gCast);
		gCast = {};
		gLeaving = {};
	}
}
