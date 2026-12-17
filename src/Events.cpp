// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
// GPL-3.0-or-later; see LICENSE and the notice at the top of main.cpp.
//
// The game's own "it happened" moments, so a pass that waited for them every frame runs when they come: SKSE's weapon draw
// events (the way RE::Light by Truman sees a draw or sheathe - its disableLights.cpp, GPL-3.0, written here from SKSE's
// event, not copied) and her cell changes. A sink only notes what happened; the main thread's passes act on it.

#include "Fade.h"
#include "HandMerge.h"
#include "Plugin.h"

namespace Plugin
{
	namespace
	{
		// a loading screen takes every light out of the scene's lists and a light of ours is not put back: kept, it lights nothing, and what it
		// lit keeps drawing it. So each is let go on the main thread and the passes make it again (Dynamic Wards' way). A sink only queues this
		// a_sceneKept: no new scene, only a save that did not load
		void AfterLoadingScreen(bool a_sceneKept = false)
		{
			// its own guard: a failed look costs only the answer, never the lights made again below. Switched off, a loading screen has emptied
			// the scene's lists, so what the native shadow held is let go here; in a scene that was kept the player update puts it back plain
			LightKit::Guarded("shadow system look", [a_sceneKept]() {
				if (ReadShadowSystemAgain() && !a_sceneKept) {
					DropNativeShadow();
				}
			});
			RenewHeldLights();
			RenewBodyLights();
			DropSheathedGlow();  // made again by its next pass
			RenewGroundLights();
			HandMerge::Drop();     // her shadow carriers too: the next player update hangs new ones
			DropBurningBanners();  // a banner lights again at its next stage
		}

		// a menu closed: the shader mod's shadows may have been switched off and saved meanwhile. The lights it would now leave out are made
		// again as plain ones; a light of RE::Light's cast natively goes back the two-step way (Hooks.cpp PlaceHerShadow)
		void AfterMenu()
		{
			if (ShadowSystemSwitchedOff()) {
				RenewHeldLights();
				RenewBodyLights();
				DropSheathedGlow();
				HandMerge::Drop();
			}
		}

		// the shader mod's own window sends no event of the game as it closes: her next draw, cast or swing and her cell change ask too. Any
		// thread: only queued
		void AskShadows()
		{
			if (ShadowSystem()) {
				if (auto* tasks = SKSE::GetTaskInterface()) {
					tasks->AddTask([]() { LightKit::Guarded("shader settings", []() { AfterMenu(); }); });
				}
			}
		}

		class LoadingWatch final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				LightKit::Guarded("loading screen event", [a_event]() {
					if (a_event && a_event->opening && std::string_view(a_event->menuName.c_str()) == RE::LoadingMenu::MENU_NAME) {
						NoteLoadingScreen(true);
					} else if (a_event && !a_event->opening && std::string_view(a_event->menuName.c_str()) == RE::LoadingMenu::MENU_NAME) {
						// the light cast natively is forgotten by the very next player update, ahead of any task queued here
						NoteLoadingScreen(false);
						if (auto* tasks = SKSE::GetTaskInterface()) {
							tasks->AddTask([]() { LightKit::Guarded("loading screen ended", []() { AfterLoadingScreen(); }); });
						}
					} else if (a_event && !a_event->opening) {
						AskShadows();
					}
				});
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		// may come from an animation thread: only a form id and a counter are handed on
		class Draws final : public RE::BSTEventSink<SKSE::ActionEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const SKSE::ActionEvent* a_event, RE::BSTEventSource<SKSE::ActionEvent>*) override
			{
				LightKit::Guarded("draw event", [a_event]() {
					using T = SKSE::ActionEvent::Type;
					const auto type = a_event && a_event->actor ? a_event->type.get() : T::kWeaponSwing;
					if (a_event && a_event->actor && a_event->actor->GetFormID() == 0x14) {
						AskShadows();
						NoteSheathedGlow();  // her draws and sheathes on VR, where her slot 0xA6 is not hooked (SheathedGlow.cpp)
						if (REL::Module::IsVR()) {
							NoteArtStarted();  // and her body art culled while her hands were down (BodyLights.cpp)
						}
					}
					if (type == T::kBeginSheathe || type == T::kEndSheathe) {
						NoteSweep(SweepWhy::kDraw);
						NoteOptionsLook();  // the sheathed net looks at the enchantment lights again (Options.cpp)
						return;
					}
					if (type != T::kBeginDraw && type != T::kEndDraw) {
						return;  // a swing, a cast or a bow in anyone's hands: an art's start or a load says what it brings
					}
					NoteSweep(SweepWhy::kDraw);
					NoteOptionsLook();
					NoteArtStarted();  // body art the game culled while sheathed is drawn again, with no start of its own
					NoteDrawing(a_event->actor->GetFormID());
					if (a_event->actor->IsPlayerRef()) {
						WatchWeaponLights();
					}
				});
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		// A draw or sheathe of any kind passes the actor's slot 0xA6 (DrawWeaponMagicHands, plugin coding 7a), and a spell's sends no SKSE draw
		// event: an NPC who draws only spells is noted here (the ground twins walk Held.cpp's list). She is always walked. Any thread: only
		// noted. Not on VR, whose slot is not read here
		struct MagicHands
		{
			static void thunk(RE::Character* a_this, bool a_draw)
			{
				func(a_this, a_draw);
				LightKit::Guarded("hands drawn", [a_this, a_draw]() {
					NoteSweep(SweepWhy::kDraw);
					if (a_draw) {
						NoteDrawing(a_this->GetFormID());
						NoteArtStarted();  // body art the game culled while the hands were down is drawn again, with no start of its own
					}
				});
			}
			static inline REL::Relocation<decltype(thunk)> func;
			static void                                    Install()
			{
				REL::Relocation<std::uintptr_t> vtbl{ RE::Character::VTABLE[0] };
				func = vtbl.write_vfunc(0xA6, thunk);
			}
		};

		class Cells final : public RE::BSTEventSink<RE::BGSActorCellEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::BGSActorCellEvent* a_event, RE::BSTEventSource<RE::BGSActorCellEvent>*) override
			{
				if (a_event && a_event->flags.get() == RE::BGSActorCellEvent::CellFlag::kEnter) {
					LightKit::Guarded("her cell", []() { AskShadows(); });
					WatchWeaponLights();
					NoteOptionsLook();
					NoteArtStarted();  // an art left behind comes back with its cell, with no start of its own
					NoteSweep(SweepWhy::kCell);
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		// what else changes which lights a weapon in a hand wants. Only noted, any thread
		class Changes final :
			public RE::BSTEventSink<RE::TESEquipEvent>,
			public RE::BSTEventSink<RE::TESDeathEvent>,
			public RE::BSTEventSink<SKSE::CameraEvent>,
			public RE::BSTEventSink<SKSE::NiNodeUpdateEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override
			{
				NoteSweep(SweepWhy::kEquip);
				// her weapon swapped while drawn: RE::Light's new enchantment light can stay out of the scene, as after a fast travel
				// a plain form id read, no game call: the player's reference is always 0x14
				if (a_event && a_event->actor && a_event->actor->GetFormID() == 0x14) {
					NoteHerEquip(a_event->baseObject);  // the main thread judges whether it was a weapon or a shield
					NoteSheathedGlow();                 // a spell put in or taken from her hands while they are down
				}
				return RE::BSEventNotifyControl::kContinue;
			}
			RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* a_event, RE::BSTEventSource<RE::TESDeathEvent>*) override
			{
				NoteSweep(SweepWhy::kDeath);
				if (a_event && a_event->actorDying && a_event->actorDying->GetFormID() == 0x14) {
					NoteSheathedGlow();  // her death puts the Flame Thrall's glow out: the pass wakes to drop it
				}
				return RE::BSEventNotifyControl::kContinue;
			}
			RE::BSEventNotifyControl ProcessEvent(const SKSE::CameraEvent*, RE::BSTEventSource<SKSE::CameraEvent>*) override
			{
				NoteSweep(SweepWhy::kCamera);
				NoteSheathedGlow();  // first or third person: the glow moves to the other node
				return RE::BSEventNotifyControl::kContinue;
			}
			RE::BSEventNotifyControl ProcessEvent(const SKSE::NiNodeUpdateEvent*, RE::BSTEventSource<SKSE::NiNodeUpdateEvent>*) override
			{
				NoteSweep(SweepWhy::kNiNode);
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		// an actor's body came or went: the fading hands look once on the main thread (TakeBodyNotes) - one null test of it here
		std::atomic<bool> gBodiesMoved{ false };

		// lights leave with an actor's 3D, and an actor may arrive with its weapon out and an enchantment light on it. Runs on the game's
		// loader and job threads inside its own 3D chain: every call below only sets a word, nothing reads the actor
		void Note3D(bool a_in)
		{
			NoteSweep(a_in ? SweepWhy::kActor3D : SweepWhy::kActor3DOut);
			gBodiesMoved.store(true, std::memory_order_relaxed);
			if (a_in) {
				NoteActorLoaded();
				NoteOptionsLook();
				NoteArtStarted();  // an art on it comes back with its 3D, with no start of its own
				NoteBodyComing();
			}
		}

		// An actor's 3D in and out, at its own two slots: the game's load event names only a reference with a script or in an alias (read in
		// the 1.6.1170 exe). A queued load returns its body at the first on a loader thread and the game stores it later; a null at the
		// second is the body let go. Any thread: only noted
		template <class T>
		struct Actor3D
		{
			static RE::NiAVObject* LoadThunk(T* a_this, bool a_backgroundLoading)
			{
				auto* root = load(a_this, a_backgroundLoading);
				if (root) {
					Note3D(true);
				}
				return root;
			}
			static void SetThunk(T* a_this, RE::NiAVObject* a_object, bool a_queue3DTasks)
			{
				// a save load sets "no body" thousands of times on actors that had none: only a body arriving or leaving is noted
				const bool had = a_this->Is3DLoaded();
				set(a_this, a_object, a_queue3DTasks);
				if (a_object || had) {
					Note3D(a_object != nullptr);
				}
			}
			static inline REL::Relocation<decltype(LoadThunk)> load;
			static inline REL::Relocation<decltype(SetThunk)>  set;
			static void                                        Install()
			{
				REL::Relocation<std::uintptr_t> vtbl{ T::VTABLE[0] };
				load = vtbl.write_vfunc(0x6A, LoadThunk);
				set = vtbl.write_vfunc(0x6C, SetThunk);
			}
		};
	}

	// a save that did not load leaves the old game: what kPreLoadGame let go is made again, as after a loading screen, and the fading
	// hands' pass, which waits for the game's next event, looks now (main thread)
	void RenewAfterFailedLoad()
	{
		LightKit::Guarded("native shadow after a failed load", []() { RestoreNativeShadow(); });
		AfterLoadingScreen(true);
		Fade::WakeHands();
	}

	void TakeBodyNotes()
	{
		if (gBodiesMoved.exchange(false, std::memory_order_relaxed)) {
			Fade::WakeHands();
		}
	}

	void WatchEvents()
	{
		static Draws        draws;
		static Cells        cells;
		static LoadingWatch loading;
		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(&loading);
		}
		Actor3D<RE::Character>::Install();
		Actor3D<RE::PlayerCharacter>::Install();
		if (!REL::Module::IsVR()) {
			MagicHands::Install();
		}
		static Changes changes;
		if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
			events->AddEventSink<RE::TESEquipEvent>(&changes);
			events->AddEventSink<RE::TESDeathEvent>(&changes);
		}
		if (auto* cameras = SKSE::GetCameraEventSource()) {
			cameras->AddEventSink(&changes);
		}
		if (auto* updates = SKSE::GetNiNodeUpdateEventSource()) {
			updates->AddEventSink(&changes);
		}
		auto* actions = SKSE::GetActionEventSource();
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (actions) {
			actions->AddEventSink(&draws);
		}
		if (player) {
			player->AsBGSActorCellEventSource()->AddEventSink(&cells);
		}
		if (!actions || !player) {
			// without them nothing tells the held lights of a draw: they look only at an actor's load and a game's load (Held.cpp)
			SKSE::log::warn("events: weapon draws {}, her cell changes {}", actions ? "watched" : "NOT watched", player ? "watched" : "NOT watched");
			return;
		}
		SKSE::log::info("events: weapon draws and her cell changes watched, spell draws {}", REL::Module::IsVR() ? "NOT watched (VR)" : "watched");
	}
}
