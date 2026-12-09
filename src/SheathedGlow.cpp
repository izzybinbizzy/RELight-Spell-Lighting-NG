// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
// GPL-3.0-or-later; see LICENSE and the notice at the top of main.cpp.
//
// The Flame Thrall's glow while the spell is put away (a player's ask, Illuminated's same switch): with the spell equipped and
// her hands down the game makes no casting art and no casting light at all (plugin coding 7, SelectSpellImpl queues the art only
// with the hands out), so with the switch on a light of ours hangs on the hand that holds the spell, in that hand's own light as
// this mod lights it (its Hand row, so the sliders and its option's strength reach it). It goes the moment her hands come out,
// where the casting light takes over. No per-frame work: the pass wakes on what changes it - an equip, her hands drawn or put
// away (her slot 0xA6, which a spell's draw passes with no SKSE draw event), a camera change, a setting, a load - and rests
// again once her hands have settled. The light rides the hand bone, so the engine moves it. Never under the magic node: the
// game takes a light there over (GenDynamic).

#include "Plugin.h"

#include <array>
#include <atomic>
#include <optional>
#include <string>

namespace Plugin
{
	namespace
	{
		constexpr RE::FormID  kFlameThrall = 0x0007E5D5;  // Skyrim.esm FlameThrall (the spell "Flame Thrall")
		constexpr const char* kLightName = "RSASheathedGlow";
		// a draw or sheathe is noted as it starts: her hands are looked at each frame until they settle, never longer than this
		constexpr int kSettleLooks = 300;

		struct Held
		{
			RE::NiPointer<RE::NiNode>       node;
			RE::NiPointer<RE::NiPointLight> light;
			RE::NiPointer<RE::BSLight>      bs;
			std::string                     key;
			float                           fade{ 0.0f };
			float                           reach{ 0.0f };
			RE::NiColor                     color{};       // the row's color it was made in: a new one makes it again
			float                           size{ 0.0f };  // the row's size it was made in: a new one makes it again
			int                             rest{ 0 };     // frames before the next try after the scene refused its light
		};
		std::array<Held, 2> gHeld{};                 // the right hand, the left; main thread only
		int                 gLooks{ kSettleLooks };  // the looks left; main thread only
		std::atomic<bool>   gNoted{ true };          // a note the pass has not taken yet; any thread
		// a light the scene refused is asked for again this many frames later, while the looks last
		constexpr int kRetryFrames = 30;

		void Drop(Held& a_held, RE::ShadowSceneNode* a_scene)
		{
			LightKit::TakeOff(a_scene, a_held.bs);
			if (a_held.light && a_held.light->parent) {
				a_held.light->parent->DetachChild(a_held.light.get());
			}
			a_held = {};
		}

		// the hand light this mod gives the Flame Thrall held in this hand, read as a light of our own; none when no layer lights it
		[[nodiscard]] std::optional<Stream> ThrallLook(RE::PlayerCharacter* a_her, bool a_left)
		{
			auto*       form = a_her->GetEquippedObject(a_left);
			const auto* spell = form ? form->As<RE::SpellItem>() : nullptr;
			if (!spell || spell->GetFormID() != kFlameThrall) {
				return std::nullopt;
			}
			for (const auto* effect : spell->effects) {
				const auto* base = effect ? effect->baseEffect : nullptr;
				const Hand* hand = base ? HandOfLight(base->data.light) : nullptr;
				if (!hand) {
					continue;
				}
				Stream s;
				s.key = hand->key;
				s.color = hand->color;
				s.fade = hand->fade;
				s.radius = hand->radius;
				s.size = hand->size;
				s.cutoff = hand->cutoff;
				s.option = hand->option;
				return s;
			}
			return std::nullopt;
		}

		// the node the light hangs on: the third-person hand bone, or in first person the body's MagicEffectsNode - the third-person
		// arms are not posed there, and a light under the first-person skeleton lights nothing on ENB (BodyLights.cpp BodyNode)
		[[nodiscard]] RE::NiNode* HandNode(RE::NiAVObject* a_third, bool a_left, bool a_firstPerson)
		{
			static const RE::BSFixedString kRight{ "NPC R Hand [RHnd]" };
			static const RE::BSFixedString kLeft{ "NPC L Hand [LHnd]" };
			static const RE::BSFixedString kBody{ "MagicEffectsNode" };
			const auto&                    name = a_firstPerson ? kBody : (a_left ? kLeft : kRight);
			auto*                          node = a_third ? a_third->GetObjectByName(name) : nullptr;
			return node ? node->AsNode() : nullptr;
		}

		// her own draws and sheathes, a spell's too: Events.cpp's 0xA6 hook is on Character's table, which hers does not share.
		// Not on VR, whose slot is not read here: there an equip and SKSE's draw events wake the pass (Events.cpp)
		struct HerHands
		{
			static void thunk(RE::PlayerCharacter* a_this, bool a_draw)
			{
				func(a_this, a_draw);
				NoteSheathedGlow();
				if (a_draw) {
					NoteArtStarted();  // her body art culled while her hands were down is drawn again (BodyLights.cpp)
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
			static void                                    Install()
			{
				REL::Relocation<std::uintptr_t> vtbl{ RE::PlayerCharacter::VTABLE[0] };
				func = vtbl.write_vfunc(0xA6, thunk);
			}
		};
	}

	void NoteSheathedGlow() noexcept { gNoted.store(true, std::memory_order_release); }

	void WatchHerHands()
	{
		if (!REL::Module::IsVR()) {
			HerHands::Install();
		}
	}

	void TickSheathedGlow()
	{
		if (gLooks <= 0 && !gNoted.load(std::memory_order_relaxed)) {
			return;
		}
		// a note is taken before her hands are read: one that comes while they are read stays for the next frame
		if (gNoted.exchange(false, std::memory_order_acquire)) {
			gLooks = kSettleLooks;
		}
		const LightKit::Cost::Pass pass{ 10, "Flame Thrall put away" };
		auto*                      her = RE::PlayerCharacter::GetSingleton();
		auto*                      scene = LightKit::Scene();
		const auto*                state = her ? her->AsActorState() : nullptr;
		const auto                 weapon = state ? state->GetWeaponState() : RE::WEAPON_STATE::kDrawn;
		auto*                      third = her ? her->Get3D(false) : nullptr;
		const bool                 settled = third && (weapon == RE::WEAPON_STATE::kSheathed || weapon == RE::WEAPON_STATE::kDrawn);
		const bool                 on = scene && third && weapon == RE::WEAPON_STATE::kSheathed && !her->IsDead() && ThrallSheathedOn() && HandLightsOn() && !AllLightsOff();
		const auto*                camera = RE::PlayerCamera::GetSingleton();
		const bool                 firstPerson = camera && camera->IsInFirstPerson();
		const auto [scale, reachScale] = OwnLightScale();
		// in first person both hands share the body node: one light there, not two at twice the strength
		const bool oneInFirst = on && firstPerson && ThrallLook(her, false).has_value();
		bool       waiting = false;  // a hand whose light the scene refused: the looks go on
		for (const bool left : { false, true }) {
			auto&      held = gHeld[left ? 1 : 0];
			const auto look = on && !(left && oneInFirst) ? ThrallLook(her, left) : std::nullopt;
			auto*      node = look ? HandNode(third, left, firstPerson) : nullptr;
			if (held.light && (!node || held.node.get() != node || held.key != look->key || held.color != look->color || held.size != look->size || held.light->parent != node)) {
				Drop(held, scene);
			}
			if (!node) {
				held.rest = 0;  // a hand with nothing to hang tries at once when it has again
				continue;
			}
			const float fade = look->fade * scale * OptionStrengthOf(look->option);
			const float reach = look->radius * reachScale;
			if (held.light) {
				// a slider moved: the same light in the row's new numbers
				if (fade != held.fade || reach != held.reach) {
					RetuneOwnLight(held.light.get(), *look, fade, reach, reach != held.reach);
					held.fade = fade;
					held.reach = reach;
				}
				continue;
			}
			if (held.rest > 0) {
				--held.rest;
				waiting = true;
				continue;
			}
			RE::NiPointLight* made = nullptr;
			auto*             bs = MakeOwnLight(*look, fade, reach, node, scene, kLightName, made);
			if (!bs || !made) {
				held.rest = kRetryFrames;
				waiting = true;
				continue;
			}
			held.node.reset(node);
			held.light.reset(made);
			held.bs.reset(bs);
			held.key = look->key;
			held.fade = fade;
			held.reach = reach;
			held.color = look->color;
			held.size = look->size;
		}
		// settled hands with every light hung rest the pass until the next note
		gLooks = settled && !waiting ? 0 : gLooks - 1;
	}

	void DropSheathedGlow()
	{
		auto* scene = LightKit::Scene();
		for (auto& held : gHeld) {
			Drop(held, scene);
		}
		NoteSheathedGlow();
	}
}
