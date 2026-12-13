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
#include <cstdint>
#include <utility>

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
			std::uint32_t                            since{ 0 };  // the update it reached its step
		};

		Native        gCast;     // the light cast now, or on its way there
		Native        gLeaving;  // the light it took over from, on its way back to plain
		std::uint32_t gUpdate{ 0 };

		// a cast light keeps its shadow at least this long before another takes over, so two lights of one strength never trade the
		// shadow every update; another takes over only when it lights her clearly more (the margin of HandMerge's spell pick)
		constexpr std::uint32_t kHold = 30;
		constexpr float         kTakesOver = HandMerge::Detail::kStickier;

		enum class Where : std::uint8_t
		{
			kOut,
			kPlain,
			kShadow,
			kQueued
		};

		// where the scene holds a light, read under the scene's light lock (other threads queue adds; the scene moves them under it); for a
		// plain entry its registration and RE::Light's mark are read back with it (the five flags AddLight stores on the entry, as
		// Options.cpp ParamsOf reads them)
		[[nodiscard]] Where Find(RE::ShadowSceneNode* a_scene, const RE::NiLight* a_light, Native* a_read = nullptr)
		{
			const auto                is = [a_light](const RE::NiPointer<RE::BSLight>& a_b) { return a_b && a_b->light.get() == a_light; };
			auto&                     rt = a_scene->GetRuntimeData();
			const RE::BSSpinLockGuard guard(rt.lightQueueLock);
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

		// how much a light lights her: its fade times its reach squared over its distance squared (as HandMerge's spell pick), 0 out of
		// reach or culled
		[[nodiscard]] float Score(const RE::NiPointLight* a_light, const RE::NiPoint3& a_her)
		{
			if (!a_light || a_light->GetAppCulled()) {
				return 0.0f;
			}
			const auto&     rt = a_light->GetLightRuntimeData();
			const float     away = a_light->world.translate.GetSquaredDistance(a_her);
			constexpr float kReach = HandMerge::Detail::kSpellReach;
			constexpr float kNearest = HandMerge::Detail::kNearest;
			if (rt.fade <= 0.0f || rt.radius.x <= 0.0f || away > kReach * kReach) {
				return 0.0f;
			}
			return rt.fade * rt.radius.x * rt.radius.x / (std::max)(away, kNearest * kNearest);
		}

		// the first half of a move: off the scene by its NiLight (the engine's own removal)
		void TakeOffNow(RE::ShadowSceneNode* a_scene, Native& a_n, Step a_step)
		{
			a_scene->RemoveLight(a_n.light.get());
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
			if (!light || !light->parent || Find(a_scene, light) != Where::kOut) {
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
			// still lights; it is not tried again until another light takes the cast
			if (!entry && toShadow) {
				if (auto* plain = a_scene->AddLight(light, a_n.plain)) {
					plain->unk060 = a_n.unk060;
				}
				a_n = {};
				return;
			}
			if (entry) {
				entry->unk060 = a_n.unk060;
			}
			if (toShadow && entry) {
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
				// still off the scene: its plain form comes back on the next update instead
				gCast.step = Step::kToPlain;
			} else if (gLeaving.step != Step::kNone) {
				return;
			} else if (gCast.step == Step::kShadow) {
				TakeOffNow(a_scene, gCast, Step::kToPlain);
			}
			gLeaving = std::move(gCast);
			gCast = {};
		}
	}

	bool NativeShadowHolds(const RE::NiLight* a_light) noexcept
	{
		return a_light && (gCast.light.get() == a_light || gLeaving.light.get() == a_light);
	}

	bool NativeShadowKind(std::uint32_t a_kind) noexcept
	{
		return (a_kind & (HandMerge::kExplosions | HandMerge::kGround | HandMerge::kEnchanted)) != 0;
	}

	void PlaceNativeShadow(bool a_on, std::uint32_t a_kinds, std::uint32_t (*a_kindOf)(RE::NiPointLight*))
	{
		auto* scene = LightKit::Scene();
		if (!scene) {
			return;
		}
		++gUpdate;
		if (gLeaving.step == Step::kToPlain || gLeaving.step == Step::kToShadow) {
			PutBack(scene, gLeaving);
		}
		if (gCast.step == Step::kToShadow || gCast.step == Step::kToPlain) {
			PutBack(scene, gCast);
		}
		// a cast light the game or RE::Light took off the scene (its explosion ended, a cell change): nothing of ours is left to give back
		if (gCast.step == Step::kShadow && (!gCast.light->parent || Find(scene, gCast.light.get()) == Where::kOut)) {
			gCast = {};
		}
		const std::uint32_t kinds = a_kinds & (HandMerge::kExplosions | HandMerge::kGround | HandMerge::kEnchanted);
		auto*               player = RE::PlayerCharacter::GetSingleton();
		auto*               body = player ? player->Get3D(false) : nullptr;
		// read only while the carrier reads (HandMerge.h Carry): her hands out, or a fight - sheathed and out of combat nothing near her
		// is read, and a light cast natively goes back to plain
		const auto* state = player ? player->AsActorState() : nullptr;
		const bool  armed = (state && state->GetWeaponState() != RE::WEAPON_STATE::kSheathed) || (player && player->IsInCombat());
		if (!a_on || kinds == 0 || !a_kindOf || !body || !armed) {
			LetGo(scene);
			return;
		}
		const auto her = body->world.translate;
		// the plain light of RE::Light's that lights her most; its kind is asked after the walk, outside the scene's lock (the owner lookup
		// walks the light's parents)
		RE::NiPointLight* best = nullptr;
		float             bestScore = 0.0f;
		{
			auto&                     rt = scene->GetRuntimeData();
			const RE::BSSpinLockGuard guard(rt.lightQueueLock);
			for (const auto& bs : rt.activeLights) {
				auto* light = bs ? netimmerse_cast<RE::NiPointLight*>(bs->light.get()) : nullptr;
				if (!light || !IsReLightLight(light) || NativeShadowHolds(light)) {
					continue;
				}
				if (const float score = Score(light, her); score > bestScore) {
					best = light;
					bestScore = score;
				}
			}
		}
		// the strongest of another kind gives no shadow of ours and hides none: the next strongest of a ticked kind is looked for again
		// on the next update
		if (best && (a_kindOf(best) & kinds) == 0) {
			best = nullptr;
		}
		const float castScore = gCast.step == Step::kShadow ? Score(gCast.light.get(), her) : 0.0f;
		if (gCast.step == Step::kShadow && castScore <= 0.0f) {
			LetGo(scene);
			return;
		}
		if (!best || gCast.step == Step::kToShadow || gCast.step == Step::kToPlain || gLeaving.step != Step::kNone) {
			return;
		}
		if (gCast.step == Step::kShadow && (gUpdate - gCast.since < kHold || bestScore <= castScore * kTakesOver)) {
			return;
		}
		LetGo(scene);
		Native next;
		next.light.reset(best);
		if (Find(scene, best, &next) != Where::kPlain) {
			return;
		}
		gCast = std::move(next);
		TakeOffNow(scene, gCast, Step::kToShadow);
	}

	void DropNativeShadow()
	{
		// a load or a loading screen takes every light out of the scene's lists: nothing is given back, the next updates choose again
		gCast = {};
		gLeaving = {};
	}
}
