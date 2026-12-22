// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
// GPL-3.0-or-later; see LICENSE and the notice at the top of main.cpp.
//
// A row of small lights along each bolt, flame spray and cone our data lights - Illuminated's row (its StreamLights.cpp):
// one stretched light cannot be drawn inside our mods.
// The projectile wears its own light at its own size (Streams.cpp); the row lights its length - lights no farther
// apart than BeamRow::kSpacing, laid again every frame to where its art ends, where it hit something, or its range (BeamRow.h, the
// same file as Illuminated's). Off on Performance (his Quality / Performance order of 2026-10-20), with All lights off, with
// its option switched off. With Dynamic Lighting on the row
// flickers (BeamRow::Flicker; under Realistic in its spell's shape, BeamRow::Pulsing), held under its cap so the peak can
// swing (BeamRow::Steady); with it off it holds still.
// Truman's call after the Lightning Bolt freeze still stands for the loader threads: the Load3D hook only notes the
// projectile and the player update queues it (Hooks.cpp TakeMagicLoads, QueueRow); every light is made, moved and taken off here
// on the main thread (UpdateRows, in the player update).
//
// CREDIT: a light cloned from one master light, marked as moving and handed to the shadow scene node - ReLight by Truman
// (github.com/TrumanGIT/ReLight, GPL-3.0-or-later, used with his permission), as Held.cpp MakeOwnLight.

#include "BeamRow.h"
#include "Fade.h"
#include "Plugin.h"
#include "StaffFired.h"

#include <cstdint>

namespace Plugin
{
	namespace
	{
		constexpr std::size_t kMostRowLights = 64;  // every row light in the scene together
		constexpr std::size_t kMostPerRow = 20;
		constexpr float       kRowPlain = 0.5f;     // every row off Community Shaders
		constexpr float       kRowHeight = 100.0f;  // a beam's usual height over the ground it lights
		constexpr const char* kRowName = "RSARow";

		std::unordered_map<RE::FormID, RowRecipe> gRecipes;  // projectile base -> its row; written once at data load, read-only after
		std::atomic<bool>                         gReady{ false };

		// the staff that fired a projectile, read once its spell or weapon is set (FiredStaff) and never again: a staff equipped later
		// neither recolors its row nor switches it off, and a row parked by a switch keeps it until it hangs again
		struct Fired
		{
			RE::FormID staff{ 0 };
			bool       read{ false };
		};

		Fired KeepFired(const RE::TESObjectREFR* a_ref, Fired a_fired)
		{
			const auto* proj = a_fired.read || !a_ref ? nullptr : a_ref->As<RE::Projectile>();
			if (proj && (proj->GetProjectileRuntimeData().spell || proj->GetProjectileRuntimeData().weaponSource)) {
				a_fired = { FiredStaff(a_ref), true };
			}
			return a_fired;
		}

		struct Live
		{
			RE::NiPointer<RE::NiAVObject>           root;
			RE::NiPointer<RE::TESObjectREFR>        ref;
			const RowRecipe*                        recipe{ nullptr };
			std::vector<RE::NiPointer<RE::BSLight>> lights;
			std::optional<RE::NiColor>              tint;                  // the art pick's color for this projectile, as its own light wears it (Brightness.cpp)
			std::uint32_t                           tintEpoch{ 0 };        // an art pick changed in the menu: the tint is read again
			Fired                                   fired;                 // the staff that fired it (KeepFired)
			std::size_t                             shadowAt{ SIZE_MAX };  // the light added as a shadow light (her row on Community Shaders)
			std::uint32_t                           shadowTryAt{ 0 };      // a shadow light the scene refused: the row is hung again from this frame
		};

		// the row pass's own frame count (a refused shadow light's retry)
		std::uint32_t           gRowFrame = 0;
		constexpr std::uint32_t kShadowRetryFrames = 60;

		// her own row's middle light is a shadow light on Community Shaders while the Streams tick is on: Community Shaders' shadow
		// system casts the stream's shadow (no carrier there)
		[[nodiscard]] bool RowShadowWanted(RE::TESObjectREFR* a_ref)
		{
			auto*      proj = a_ref ? a_ref->As<RE::Projectile>() : nullptr;
			const auto shooter = proj ? proj->GetProjectileRuntimeData().shooter.get() : RE::NiPointer<RE::TESObjectREFR>{};
			return ShadowSystem() && !AllLightsOff() && SpellShadowOn(SpellShadow::kStreams) && shooter && shooter->IsPlayerRef();
		}
		// a projectile parked while it flies, with the staff that fired it
		struct Waiting
		{
			RE::NiPointer<RE::TESObjectREFR> ref;
			Fired                            fired;
		};
		std::unordered_map<const RE::NiAVObject*, Live> gLive;  // main thread
		std::size_t                                     gLights = 0;
		std::size_t                                     gMade = 0;
		std::mutex                                      gQueueLock;
		std::vector<RE::FormID>                         gQueue;               // projectiles loaded this frame, by form id, for the next (under gQueueLock)
		std::atomic<bool>                               gRowsAwake{ false };  // set under gQueueLock, so a load is never missed as the pass goes to sleep
		// a projectile whose row a switch took off while it still flies (Performance, All lights off, its option, the light
		// cap): hung again when the rows come back, or a held stream stays bare until the next cast (main thread)
		std::vector<Waiting> gParked;

		// a cone's cloud: its art leaves world-space particles along the path, so its one light hangs in the
		// node the cone hangs in - which stays when the cone's 3D goes - and is moved there every frame (main thread)
		struct Cloud
		{
			RE::NiPointer<RE::NiAVObject>    root;  // the cone's 3D, while it flies
			RE::NiPointer<RE::TESObjectREFR> ref;
			RE::NiPointer<RE::NiNode>        holder;  // the node the cone hung in, which holds the light
			RE::NiPointer<RE::BSLight>       light;
			const RowRecipe*                 recipe{ nullptr };
			RE::FormID                       spell{ 0 };  // its Lights by Item color, read after the cone is gone too
			RE::FormID                       staff{ 0 };  // the staff that fired it: its pick when the spell has none
			RE::NiPoint3                     launch;
			RE::NiPoint3                     spot;
			float                            sinceEnd{ -1.0f };  // seconds since the cone ended; below 0 while it flies
			int                              nature{ -1 };       // its nature kind (NatureKind.h index), -1 for none
			bool                             read{ false };      // spell and staff read: once the cone carries its spell or weapon
		};
		std::vector<Cloud>    gClouds;
		constexpr std::size_t kMostClouds = 8;

		// a cone whose cloud light could not hang yet (its 3D not in the world yet, the
		// cap): tried again every frame for a while (UpdateRows)
		struct CloudWait
		{
			RE::NiPointer<RE::TESObjectREFR> ref;
			Fired                            fired{};  // the staff that fired it (KeepFired)
			std::uint32_t                    frames{ 0 };
			bool                             stood{ false };  // its 3D was there: gone after that, the cone has ended
		};
		std::vector<CloudWait>  gCloudWait;
		constexpr std::uint32_t kCloudTries = 600;  // about ten seconds of frames: a cone's cast and its cloud's life

		// Illuminated's row, the same numbers (its 1.4: the row came off its cap, so Vanilla and ENB were trimmed to Community
		// Shaders' lift)
		[[nodiscard]] float RowStrengthFor(Lighting a_lighting)
		{
			switch (a_lighting) {
			case Lighting::kVanilla:
				return BeamRow::gTune.vanilla.load(std::memory_order_relaxed);
			case Lighting::kEnb:
				return BeamRow::gTune.enb.load(std::memory_order_relaxed);
			default:
				return 1.0f;
			}
		}

		// Community Shaders draws a row light at 4x its fade, so twice the reach laid; drawn plain a row reaches only that
		[[nodiscard]] float RowReachFor(Lighting a_lighting)
		{
			return a_lighting == Lighting::kShaders ? 1.0f : 2.0f;
		}

		[[nodiscard]] bool RowsOn() { return !PerformanceMode() && !AllLightsOff(); }

		// Community Shaders draws an inverse-square point light at four times its fade and writes back the reach that gives, so the
		// cutoff is set for that (laid reach 197 read 389 otherwise)
		constexpr float kDrawnTimes = 4.0f;

		[[nodiscard]] float IslRoom(float a_radius)
		{
			return a_radius * a_radius + LightKit::kK * LightKit::kLightSize * LightKit::kLightSize * 0.5f;
		}

		// the strongest fade a row light of this reach can take on Community Shaders before its cutoff passes its top
		[[nodiscard]] float IslTop(float a_radius)
		{
			return Isl::kHighestCutoff * IslRoom(a_radius) / (kDrawnTimes * LightKit::kK);
		}

		// a light's strength, reach and color written whole; past its top the reach would grow instead of the light brightening
		void Dress(RE::NiPointLight* a_light, const RE::NiColor& a_color, float a_fade, float a_radius, bool a_isl)
		{
			const auto turn = LightKit::Turn();  // an effect or cell pass can restore and dim a row light on another thread
			auto&      data = a_light->GetLightRuntimeData();
			data.diffuse = a_color;
			data.fade = a_fade;
			data.radius = { a_radius, a_radius, LightKit::kLightSize };
			a_light->SetLightAttenuation(a_radius);
			if (a_isl) {
				data.fade = (std::min)(a_fade, IslTop(a_radius));
				Isl::SetOwn(a_light);
				Isl::SetCutoff(a_light, kDrawnTimes * LightKit::kK * data.fade / IslRoom(a_radius));
			} else if (LightLimitFix()) {
				Isl::SetOwnLinear(a_light);
			} else {
				data.ambient = LightKit::Tenth(a_color);
			}
		}

		// where a row starts and which way it runs: a bolt along its model's +Y from its root; a flame spray or cone along the
		// projectile's own aim from where it stands (a spray's model points another way - measured 2026-10-11: its forward is -X)
		struct Axis
		{
			RE::NiPoint3 start;
			RE::NiPoint3 dir{ 0.0f, 1.0f, 0.0f };
		};

		[[nodiscard]] Axis AxisOf(const RE::TESObjectREFR* a_ref, const RE::NiAVObject* a_root, bool a_beam)
		{
			if (a_beam) {
				return { a_root->world.translate, a_root->world.rotate * RE::NiPoint3{ 0.0f, 1.0f, 0.0f } };
			}
			const float pitch = a_ref->GetAngleX(), yaw = a_ref->GetAngleZ();
			return { a_ref->GetPosition(), { std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), -std::sin(pitch) } };
		}

		// how far along the axis the drawn art reaches (its geometry's bounds); 0 when nothing is drawn
		[[nodiscard]] float DrawnLength(RE::NiAVObject* a_root, const Axis& a_axis)
		{
			float reach = 0.0f;
			RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* a_geometry) {
				const auto& bound = a_geometry->worldBound;
				if (bound.radius > 0.0f) {
					reach = (std::max)(reach, (bound.center - a_axis.start).Dot(a_axis.dir) + bound.radius);
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			});
			return std::isfinite(reach) ? reach : 0.0f;
		}

		// where a row runs right now and how long it is: a bolt that hit something runs straight from its root to that impact (the
		// lightning is drawn to what it hit), one in the open along its model as far as its art is drawn; a flame spray or cone along
		// its aim, never past its newest impact. Never past the range
		struct Path
		{
			Axis  axis;
			float length{ 0.0f };
		};

		[[nodiscard]] Path PathOf(RE::TESObjectREFR* a_ref, RE::NiAVObject* a_root, bool a_beam)
		{
			Path  path{ AxisOf(a_ref, a_root, a_beam) };
			auto* proj = a_ref ? a_ref->As<RE::Projectile>() : nullptr;
			if (!proj) {
				return path;
			}
			auto&       rt = proj->GetProjectileRuntimeData();
			const auto* base = proj->GetProjectileBase();
			// a cone flies: what is left of its range runs from where it is now
			path.length = base && base->IsCone() ? (std::max)(rt.range - rt.distanceMoved, 0.0f) : rt.range;
			// only a bolt stops where its art is drawn: a spray's geometry reads far shorter than its flames (Flames 230 of 768)
			if (a_beam) {
				if (const float drawn = DrawnLength(a_root, path.axis); drawn > 1.0f && drawn < path.length) {
					path.length = drawn;
				}
			}
			for (const auto* impact : rt.impacts) {  // the newest impact comes first
				if (impact) {
					const auto  hit = impact->desiredTargetLoc - path.axis.start;
					const float d = a_beam ? hit.Length() : hit.Dot(path.axis.dir);  // a spray along its aim: a passed impact is behind it
					if (d > 1.0f && d < rt.range && (a_beam || d < path.length)) {
						path.length = d;
						if (a_beam) {
							path.axis.dir = hit / d;
						}
					}
					break;
				}
			}
			if (!std::isfinite(path.length)) {
				path.length = 0.0f;
			}
			return path;
		}

		void Forget(const RE::NiAVObject* a_root, RE::ShadowSceneNode* a_scene)
		{
			const auto it = gLive.find(a_root);
			if (it == gLive.end()) {
				return;
			}
			for (auto& bs : it->second.lights) {
				if (!bs) {
					continue;
				}
				LightKit::TakeOff(a_scene, bs);
				if (auto* light = bs->light.get(); light && light->parent) {
					light->parent->DetachChild(light);  // no light node left on a projectile that lives on
				}
			}
			gLights -= (std::min)(gLights, it->second.lights.size());
			gLive.erase(it);
		}

		// the row's middle light made anew as a shadow light, or its shadow light as a plain one, while the rest shine on: the old one goes
		// only once the new one is in the scene. Refused or not made, the row stays as it is and is asked again later
		void SwapRowShadow(Live& a_live, RE::ShadowSceneNode* a_scene, bool a_shadow)
		{
			a_live.shadowTryAt = gRowFrame + kShadowRetryFrames;
			auto*      node = a_live.root ? a_live.root->AsNode() : nullptr;
			const auto at = a_shadow ? a_live.lights.size() / 2 : a_live.shadowAt;
			auto*      light = node && at < a_live.lights.size() ? LightKit::CloneLight() : nullptr;
			if (!light) {
				return;
			}
			light->name = kRowName;
			light->fadeAmount = kMovingLightMark;
			Dress(light, a_live.recipe->color, 0.0f, 1.0f, InverseSquare());  // dark until UpdateRows lays it out
			light->local.translate = {};
			light->local.scale = 1.0f;
			auto* bs = LightKit::Hang(node, light, a_scene, 2.0f, true, a_shadow);
			if (!bs) {
				return;
			}
			if (auto& old = a_live.lights[at]) {
				LightKit::TakeOff(a_scene, old);
				if (auto* was = old->light.get(); was && was->parent) {
					was->parent->DetachChild(was);
				}
			}
			a_live.lights[at].reset(bs);
			a_live.shadowAt = a_shadow ? at : SIZE_MAX;
			a_live.shadowTryAt = 0;
		}

		// every live 3D a test picks, let go: all collected first, as Forget erases from gLive
		template <class Pick>
		void ForgetIf(RE::ShadowSceneNode* a_scene, Pick a_pick)
		{
			std::vector<const RE::NiAVObject*> picked;
			for (const auto& [root, live] : gLive) {
				if (a_pick(live)) {
					picked.push_back(root);
				}
			}
			for (const auto* root : picked) {
				Forget(root, a_scene);
			}
		}

		// a cloud's light is the spell's one light: on Performance too, off with All lights off and its patch's switch
		[[nodiscard]] bool CloudSwitchedOn(const RowRecipe& a_rec)
		{
			return !AllLightsOff() && (a_rec.option == kNone || OptionLit(a_rec.option));
		}

		[[nodiscard]] const RowRecipe* CloudRecipe(const RE::TESObjectREFR* a_ref)
		{
			const auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
			const auto  it = base ? gRecipes.find(base->GetFormID()) : gRecipes.end();
			return it != gRecipes.end() && it->second.cloud ? &it->second : nullptr;
		}

		void DropCloud(Cloud& a_cloud, RE::ShadowSceneNode* a_scene)
		{
			if (!a_cloud.light) {
				return;
			}
			LightKit::TakeOff(a_scene, a_cloud.light);
			if (auto* light = a_cloud.light->light.get(); light && light->parent) {
				light->parent->DetachChild(light);
			}
		}

		// one light where a cone's cloud is, hung beside the cone and dark until MoveClouds places it; false: not now, try again
		[[nodiscard]] bool HangCloud(RE::TESObjectREFR* a_ref, RE::ShadowSceneNode* a_scene, Fired a_fired)
		{
			auto*       root = a_ref ? a_ref->Get3D() : nullptr;
			auto*       holder = root ? root->parent : nullptr;
			const auto* rec = CloudRecipe(a_ref);
			const bool  listed = root && std::ranges::any_of(gClouds, [root](const Cloud& a_c) { return a_c.root.get() == root; });
			if (!rec || listed) {
				return true;  // not a cloud of ours, or lit already
			}
			// switched off: kept waiting (CloudSwitchedOn below), so turning it on while the cone still stands hangs its light
			if (!a_scene || !holder || gClouds.size() >= kMostClouds || !CloudSwitchedOn(*rec)) {
				return false;
			}
			auto* light = LightKit::CloneLight();
			if (!light) {
				return false;
			}
			light->name = kRowName;                // a row light to every pass that walks the scene (IsRowLight)
			light->fadeAmount = kMovingLightMark;  // so RE::Light's flicker prevention lets a moving light reach every surface
			Dress(light, rec->color, 0.0f, 1.0f, InverseSquare());
			light->local.translate = holder->world.Invert() * a_ref->GetPosition();
			light->local.scale = 1.0f;
			auto* bs = LightKit::Hang(holder, light, a_scene, 2.0f);
			if (!bs) {
				return false;
			}
			const auto* proj = a_ref->As<RE::Projectile>();
			const auto* spell = proj ? proj->GetProjectileRuntimeData().spell : nullptr;
			const auto  fired = KeepFired(a_ref, a_fired);
			gClouds.push_back({ RE::NiPointer<RE::NiAVObject>(root), RE::NiPointer<RE::TESObjectREFR>(a_ref), RE::NiPointer<RE::NiNode>(holder),
				RE::NiPointer<RE::BSLight>(bs), rec, spell ? spell->GetFormID() : 0, fired.staff,
				a_ref->GetPosition(), a_ref->GetPosition(), -1.0f, NatureIndexOf(a_ref->GetBaseObject()), fired.read });
			return true;
		}

		// one cloud's light this frame: on its cone's path while the cone flies, then where it was, fading out over the cloud's
		// life; dark while its switch is off; false once it has faded or the node holding it left the world
		[[nodiscard]] bool MoveCloud(Cloud& a_c, float a_delta)
		{
			if (a_c.root && a_c.root->parent && a_c.ref && a_c.ref->Get3D() == a_c.root.get()) {
				a_c.spot = a_c.launch + (a_c.ref->GetPosition() - a_c.launch) * BeamRow::kCloudAlong;
				if (const auto* proj = a_c.read ? nullptr : a_c.ref->As<RE::Projectile>()) {
					const auto& rt = proj->GetProjectileRuntimeData();
					if (rt.spell || rt.weaponSource) {  // hung before its launch data was set: read once it is
						a_c.spell = rt.spell ? rt.spell->GetFormID() : 0;
						a_c.staff = FiredStaff(proj);
						a_c.read = true;
					}
				}
			} else if (a_c.sinceEnd < 0.0f) {
				a_c.sinceEnd = 0.0f;
				a_c.root.reset();  // the cone is let go: only where its cloud is stays
				a_c.ref.reset();
			} else {
				a_c.sinceEnd += a_delta;
			}
			auto*       light = a_c.light ? netimmerse_cast<RE::NiPointLight*>(a_c.light->light.get()) : nullptr;
			const float left = BeamRow::CloudFade(a_c.sinceEnd, BeamRow::kCloudLife);
			if (!light || !a_c.holder || !a_c.holder->parent || !a_c.recipe || left <= 0.0f) {
				return false;
			}
			const auto& rec = *a_c.recipe;
			const bool  isl = InverseSquare();
			// a cone's cloud is a stream's light too: the streams' strength reaches it, and its switch's own
			const float brightNow = Brightness() * VanillaStrength() * StrengthOf(Strength::kStreams) * OptionStrengthOf(rec.option);
			// one light, not a row: where the inverse-square cap holds, its reach (and with it that cap) is its own
			const float reach = rec.reach * Reach() * (isl ? BeamRow::gTune.cloudReachShaders.load(std::memory_order_relaxed) : RowReachFor(LightingFound()));
			const float steady = BeamRow::Steady(rec.fade * brightNow * RowStrengthFor(LightingFound()), isl ? IslTop(reach) * (std::min)(brightNow, 1.0f) : 0.0f);
			RE::NiColor color = rec.color;
			auto        own = a_c.spell ? Fade::Items::ChoiceColor(a_c.spell) : std::nullopt;
			if (!own && a_c.staff) {
				own = Fade::Items::ChoiceColor(a_c.staff);
			}
			if (own) {
				color = *own;  // the spell's or staff's chosen color
			}
			color = VanillaLook(color);  // after the override, as the caster light (Brightness.cpp)
			// its switch or its nature kind off: dark, still tracked, so it lights again if that comes back on before it fades
			const bool off = !CloudSwitchedOn(rec) || (a_c.nature >= 0 && AnyNatureOff() && !NatureLightsOn(a_c.nature));
			Dress(light, color, off ? 0.0f : steady * left, reach, isl);
			light->local.translate = a_c.holder->world.Invert() * a_c.spot;
			RE::NiUpdateData update{};
			light->Update(update);
			return true;
		}

		void MoveClouds(RE::ShadowSceneNode* a_scene)
		{
			const float delta = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.25f);
			for (auto it = gClouds.begin(); it != gClouds.end();) {
				if (MoveCloud(*it, delta)) {
					++it;
				} else {
					DropCloud(*it, a_scene);
					it = gClouds.erase(it);
				}
			}
		}

		// its spell, or the staff that fired it (a_staff, kept by the projectile), set to Off in Lights by Item (the choice reads
		// black; a chosen black lights nothing either): no row, so it holds none of the scene's row lights a lit row could use
		bool SpellRowOff(const RE::TESObjectREFR* a_ref, RE::FormID a_staff)
		{
			const auto own = FiredChoice(a_ref, a_staff);
			// a spray of a nature kind switched off wears no row either
			return (own && own->red <= 0.0f && own->green <= 0.0f && own->blue <= 0.0f) ||
			       (a_ref && AnyNatureOff() && !NatureLightsOn(NatureIndexOf(a_ref->GetBaseObject())));
		}

		// true once the projectile wears its row; a_fired: the staff that fired it, read here if not yet, kept by the caller
		bool Hang(RE::TESObjectREFR* a_ref, RE::ShadowSceneNode* a_scene, Fired& a_fired)
		{
			a_fired = KeepFired(a_ref, a_fired);
			auto*      root = a_ref ? a_ref->Get3D() : nullptr;
			auto*      node = root ? root->AsNode() : nullptr;
			auto*      base = a_ref ? a_ref->GetBaseObject() : nullptr;
			auto*      proj = a_ref ? a_ref->As<RE::Projectile>() : nullptr;
			const auto recipe = base ? gRecipes.find(base->GetFormID()) : gRecipes.end();
			if (node && gLive.contains(node)) {
				return true;
			}
			if (!node || !node->parent || !proj || recipe == gRecipes.end() || gLights >= kMostRowLights) {
				return false;
			}
			if ((recipe->second.option != kNone && !OptionLit(recipe->second.option)) || SpellRowOff(a_ref, a_fired.staff)) {
				return false;
			}
			const bool isl = InverseSquare();
			const auto most = isl ? kMostPerRow : static_cast<std::size_t>(BeamRow::PlainLights());
			const auto want = BeamRow::Lay(proj->GetProjectileRuntimeData().range, static_cast<int>(most), recipe->second.reach, kRowHeight);
			const auto n = (std::min)(want.size(), kMostRowLights - gLights);
			// a change of the Streams tick while it flies, or a shadow light the scene refused, hangs the row again (UpdateRows)
			const bool rowShadow = RowShadowWanted(a_ref);
			Live       live{ RE::NiPointer<RE::NiAVObject>(node), RE::NiPointer<RE::TESObjectREFR>(a_ref), &recipe->second, {}, TintOf(base),
				TintEpoch(), a_fired };
			for (std::size_t i = 0; i < n; ++i) {
				auto* light = LightKit::CloneLight();
				if (!light) {
					break;
				}
				light->name = kRowName;
				light->fadeAmount = kMovingLightMark;                 // so RE::Light's flicker prevention lets a moving light reach every surface
				Dress(light, recipe->second.color, 0.0f, 1.0f, isl);  // dark until UpdateRows lays it out
				light->local.translate = {};
				light->local.scale = 1.0f;
				const bool shadowHere = rowShadow && i == n / 2;
				auto*      bs = LightKit::Hang(node, light, a_scene, 2.0f, true, shadowHere);
				// the scene refused the shadow light (its shadow room is full): a plain light takes the same spot, so the row keeps its
				// middle; the shadow is asked for again once shadowTryAt comes (below)
				if (!bs && shadowHere) {
					if (auto* plain = LightKit::CloneLight()) {
						plain->name = kRowName;
						plain->fadeAmount = kMovingLightMark;
						Dress(plain, recipe->second.color, 0.0f, 1.0f, isl);
						plain->local.translate = {};
						plain->local.scale = 1.0f;
						bs = LightKit::Hang(node, plain, a_scene, 2.0f, true, false);
					}
				} else if (bs && shadowHere) {
					live.shadowAt = live.lights.size();
				}
				if (bs) {
					live.lights.emplace_back(bs);
				}
			}
			if (live.lights.empty()) {
				return false;
			}
			if (rowShadow && live.shadowAt >= live.lights.size()) {
				live.shadowTryAt = gRowFrame + kShadowRetryFrames;
			}
			if (gMade < 6) {
				SKSE::log::info("[ROW] {:08X} | {} light(s) along {:.0f} | reach target {:.0f} | fade {:.2f}", base->GetFormID(), live.lights.size(),
					proj->GetProjectileRuntimeData().range, recipe->second.reach, recipe->second.fade);
			}
			++gMade;
			gLights += live.lights.size();
			gLive.emplace(node, std::move(live));
			return true;
		}

		// a concentration stream whose caster no longer casts it (a weapon equipped mid-cast leaves the spray behind): its row
		// rests dark. A fire-and-forget bolt outlives its cast and is never cut. Main thread.
		[[nodiscard]] bool CasterStopped(RE::TESObjectREFR* a_ref)
		{
			auto* proj = a_ref ? a_ref->As<RE::Projectile>() : nullptr;
			if (!proj) {
				return false;
			}
			auto& rt = proj->GetProjectileRuntimeData();
			if (!rt.spell || rt.spell->GetCastingType() != RE::MagicSystem::CastingType::kConcentration) {
				return false;
			}
			// only a hand's cast is judged: a scripted cast goes through the instant caster, which never holds the spell
			if (rt.castingSource != RE::MagicSystem::CastingSource::kLeftHand && rt.castingSource != RE::MagicSystem::CastingSource::kRightHand) {
				return false;
			}
			const auto shooter = rt.shooter.get();
			auto*      actor = shooter ? shooter->As<RE::Actor>() : nullptr;
			if (!actor) {
				return false;
			}
			auto* caster = actor->GetMagicCaster(rt.castingSource);
			return !caster || caster->state.get() == RE::MagicCaster::State::kNone || caster->currentSpell != rt.spell;
		}

		void Move()
		{
			const bool isl = InverseSquare();
			// the two sliders, then the per-lighting strength the rows were tuned with (no plain-drawing step:
			// RowStrengthFor already holds the Vanilla / ENB difference)
			const float brightNow = Brightness() * VanillaStrength() * StrengthOf(Strength::kStreams);
			const float bright = brightNow * RowStrengthFor(LightingFound()), reachPct = Reach();
			const auto  epoch = TintEpoch();
			// Dynamic Lighting (this session's, as the data was read with) makes the row flicker: a spray's own light is steady
			// on its own, so the row shimmers by itself while the switch is on
			static const auto start = std::chrono::steady_clock::now();
			const double      seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			const bool        flickers = DynamicLightingThisSession();
			RE::NiUpdateData  update{};
			for (auto& [root, live] : gLive) {
				const auto& rec = *live.recipe;
				const auto  path = PathOf(live.ref.get(), live.root.get(), rec.beam);
				const auto& axis = path.axis;
				const float length = path.length;
				if (length <= 1.0f || CasterStopped(live.ref.get())) {  // nothing drawn, or no one casting it: the row rests dark
					for (auto& bs : live.lights) {
						if (auto* light = bs ? netimmerse_cast<RE::NiPointLight*>(bs->light.get()) : nullptr) {
							Dress(light, rec.color, 0.0f, 1.0f, isl);
						}
					}
					continue;
				}
				const auto                        toLocal = live.root->world.Invert();
				static std::vector<BeamRow::Spot> row;  // main thread; its storage kept from row to row and frame to frame
				BeamRow::Lay(row, length, static_cast<int>(live.lights.size()), rec.reach, kRowHeight);
				if (live.tintEpoch != epoch) {
					const auto* base = live.ref ? live.ref->GetBaseObject() : nullptr;
					live.tint = base ? TintOf(base) : std::nullopt;
					live.tintEpoch = epoch;
				}
				// no tint of its own: the shared copy's color now, which a menu pick may have changed (RecolorStreamLights)
				const RE::Color worn = rec.copy ? rec.copy->data.color : RE::Color{};
				RE::NiColor     color = live.tint ? *live.tint :
				                        rec.copy  ? RE::NiColor{ worn.red / 255.0f, worn.green / 255.0f, worn.blue / 255.0f } :
				                                    rec.color;
				auto*           fired = live.ref ? live.ref->As<RE::Projectile>() : nullptr;
				auto*           spell = fired ? fired->GetProjectileRuntimeData().spell : nullptr;
				live.fired = KeepFired(fired, live.fired);
				if (const auto own = FiredChoice(fired, live.fired.staff)) {
					color = *own;  // the spell's or staff's chosen color reaches its row too
				}
				color = VanillaLook(color);
				// under Realistic the row pulses in its spell's shape, as the hand casting it does (BeamRow::Pulsing)
				const auto  kind = flickers && PulseRealistic() ? LightKit::PulseKindOfSpell(spell) : Pulse::Kind::kNone;
				const auto  seed = static_cast<std::uint32_t>(std::hash<const void*>{}(live.root.get()));
				const float own = OptionStrengthOf(rec.option);  // its switch's own strength (1 for Projectile Lights, the streams' kind)
				// the shadow light keeps the middle spot of the layout as it is now, and the light that had that spot takes the shadow
				// light's own: a row an impact cuts short keeps its shadow while it is lit
				const std::size_t mid = row.size() / 2;
				for (std::size_t li = 0; li < live.lights.size(); ++li) {
					auto* light = live.lights[li] ? netimmerse_cast<RE::NiPointLight*>(live.lights[li]->light.get()) : nullptr;
					if (!light) {
						continue;
					}
					std::size_t i = li;
					if (live.shadowAt < live.lights.size() && !row.empty()) {
						i = li == live.shadowAt ? mid : li == mid ? live.shadowAt :
						                                            li;
					}
					if (row.empty() || i >= row.size()) {  // a row cut so short it needs fewer: the spare lights rest dark at the hand
						Dress(light, color, 0.0f, 1.0f, isl);
						light->local.translate = {};
						continue;
					}
					const auto& s = row[i];
					const float reach = s.reach * reachPct * RowReachFor(LightingFound());
					// at full strength five lights wash a stream out white off Community Shaders
					const float want = rec.fade * s.strength * bright * own * (isl ? 1.0f : kRowPlain);
					// a dimmer Brightness lowers the cap too, so the sliders still reach a capped row
					const float steady = BeamRow::Steady(want, isl ? IslTop(reach) * (std::min)(brightNow * own, 1.0f) : 0.0f);
					Dress(light, color, steady * (flickers ? BeamRow::Pulsing(kind, seconds, i, seed) : 1.0f), reach, isl);
					light->local.translate = toLocal * (axis.start + axis.dir * (s.along * length));  // on the path, in the root's units
					if (static std::size_t told = 0; told < 6) {
						++told;
						SKSE::log::info("[ROW-LAID] {} light(s) over {:.0f} | reach {:.0f} | strength {:.2f} steady {:.2f} (set {:.2f}, top {:.2f}) | brightness {:.2f} | color {:.0f},{:.0f},{:.0f}{} | {}",
							row.size(), length, reach, want, steady, light->GetLightRuntimeData().fade, isl ? IslTop(reach) : 0.0f, bright, color.red * 255.0f,
							color.green * 255.0f, color.blue * 255.0f, live.tint ? " (the art pick's)" : "", flickers ? "flickers" : "steady");
					}
					light->Update(update);
				}
			}
		}
	}

	RE::FormID FiredStaff(const RE::TESObjectREFR* a_ref)
	{
		const auto* staff = StaffFired::Of(a_ref ? a_ref->As<RE::Projectile>() : nullptr);
		return staff ? staff->GetFormID() : 0;
	}

	std::optional<RE::NiColor> FiredChoice(const RE::TESObjectREFR* a_ref, RE::FormID a_staff)
	{
		const auto* proj = a_ref ? a_ref->As<RE::Projectile>() : nullptr;
		if (!proj) {
			return std::nullopt;
		}
		const auto& data = proj->GetProjectileRuntimeData();
		if (const auto own = data.spell ? Fade::Items::ChoiceColor(data.spell->GetFormID()) : std::nullopt) {
			return own;
		}
		// a staff fires its enchantment: the choice is the staff's own
		return a_staff ? Fade::Items::ChoiceColor(a_staff) : std::nullopt;
	}

	void SetRowRecipes(std::unordered_map<RE::FormID, RowRecipe>&& a_recipes)
	{
		if (gReady.load(std::memory_order_acquire)) {
			return;  // once a session: a loader thread may be reading them
		}
		gRecipes = std::move(a_recipes);
		gReady.store(true, std::memory_order_release);
		const auto beams = std::ranges::count_if(gRecipes, [](const auto& a_r) { return a_r.second.beam; });
		SKSE::log::info("rows: {} bolt(s) and {} spray(s) / cone(s) wear a row of lights along their length (at most {} per row, {} in the scene)",
			beams, gRecipes.size() - static_cast<std::size_t>(beams), kMostPerRow, kMostRowLights);
	}

	void QueueRow(RE::TESObjectREFR* a_ref)
	{
		auto* base = a_ref && gReady.load(std::memory_order_acquire) ? a_ref->GetBaseObject() : nullptr;
		if (!base || !gRecipes.contains(base->GetFormID())) {
			return;
		}
		// by its form id: no note of ours keeps a projectile alive, and the next frame looks it up as it is then (released, or of a
		// world a save load replaced: nothing, or the live projectile that took its id, judged like any other)
		std::lock_guard l{ gQueueLock };
		gQueue.push_back(a_ref->GetFormID());
		gRowsAwake.store(true, std::memory_order_relaxed);
	}

	void UpdateRows()
	{
		// asleep with nothing flying, parked or waiting: the load of a projectile that wears a row wakes it (QueueRow)
		if (!gRowsAwake.load(std::memory_order_relaxed)) {
			return;
		}
		++gRowFrame;
		const LightKit::Cost::Pass pass{ 9, "rows" };
		auto*                      scene = LightKit::Scene();
		// main thread; swapped with the queue, so neither list's storage is made again each frame. Each id is looked up now: only a live
		// projectile whose base still wears a row and whose 3D is in the world is held, for this frame
		static std::vector<RE::FormID> ids;
		ids.clear();
		{
			std::lock_guard l{ gQueueLock };
			ids.swap(gQueue);
		}
		std::vector<RE::NiPointer<RE::TESObjectREFR>> queued;
		queued.reserve(ids.size());
		for (const auto id : ids) {
			RE::NiPointer<RE::TESObjectREFR> ref(RE::TESForm::LookupByID<RE::TESObjectREFR>(id));
			const auto*                      base = ref ? ref->GetBaseObject() : nullptr;
			if (!base || !gRecipes.contains(base->GetFormID())) {
				continue;
			}
			// a cone goes to its cloud's wait even before its 3D is in the world (gCloudWait tries it again); the rest need it there now
			const auto* root = ref->Get3D();
			if (CloudRecipe(ref.get()) || (root && root->parent)) {
				queued.push_back(std::move(ref));
			}
		}
		// a cone's cloud light is the spell's one light: hung on Performance too (CloudOn), never parked - tried again while it waits
		std::erase_if(queued, [](const auto& a_ref) {
			if (!CloudRecipe(a_ref.get())) {
				return false;
			}
			gCloudWait.push_back({ a_ref });
			return true;
		});
		std::erase_if(gCloudWait, [scene](CloudWait& a_w) {
			a_w.fired = KeepFired(a_w.ref.get(), a_w.fired);
			const bool stands = a_w.ref->Get3D() != nullptr;
			const bool ended = a_w.stood && !stands;
			a_w.stood = stands;
			return ended || HangCloud(a_w.ref.get(), scene, a_w.fired) || ++a_w.frames >= kCloudTries;
		});
		const bool on = RowsOn();
		// gone (its 3D out of the world or rebuilt), switched off, or every row off: taken off the scene now
		ForgetIf(scene, [](const Live& a_live) {
			const bool  gone = !a_live.root->parent || !a_live.ref || a_live.ref->Get3D() != a_live.root.get();
			const Fired fired = gone ? a_live.fired : KeepFired(a_live.ref.get(), a_live.fired);
			const bool  off = gone || !RowsOn() || (a_live.recipe->option != kNone && !OptionLit(a_live.recipe->option)) ||
			                  SpellRowOff(a_live.ref.get(), fired.staff);
			if (off && !gone) {
				gParked.push_back({ a_live.ref, fired });
			}
			return off;
		});
		// its shadow wanted and not there (the tick moved, or the scene refused it a while ago), or there and not wanted
		if (scene) {
			for (auto& [root, live] : gLive) {
				if (const bool want = RowShadowWanted(live.ref.get()); gRowFrame >= live.shadowTryAt && want != (live.shadowAt < live.lights.size())) {
					SwapRowShadow(live, scene, want);
				}
			}
		}
		if (!on || !scene) {
			for (const auto& ref : queued) {
				gParked.push_back({ ref, KeepFired(ref.get(), {}) });  // kept: tried again once rows are on and the scene is there
			}
		} else {
			// kept while its option or the light cap still holds it back, so it is tried again
			for (auto it = gParked.begin(); it != gParked.end();) {  // a hung one leaves; one still held back keeps the staff Hang read
				it = RowsOn() && Hang(it->ref.get(), scene, it->fired) ? gParked.erase(it) : std::next(it);
			}
			for (const auto& ref : queued) {
				Fired fired = KeepFired(ref.get(), {});
				if (!RowsOn() || !Hang(ref.get(), scene, fired)) {
					gParked.push_back({ ref, fired });
				}
			}
		}
		queued.clear();  // its references let go now: the pass may sleep before the next frame comes round
		// only what still flies stays parked: a long stretch on Performance would otherwise keep every spray projectile
		std::erase_if(gParked, [](const Waiting& a_w) {
			const auto* root = a_w.ref ? a_w.ref->Get3D() : nullptr;
			return !root || !root->parent;
		});
		if (!gClouds.empty()) {
			MoveClouds(scene);
		}
		if (!gLive.empty()) {
			Move();
		}
		if (gLive.empty() && gClouds.empty() && gCloudWait.empty() && gParked.empty()) {
			std::lock_guard l{ gQueueLock };
			if (gQueue.empty()) {
				gRowsAwake.store(false, std::memory_order_relaxed);
			}
		}
	}

	void DropRows()
	{
		auto* scene = LightKit::Scene();
		ForgetIf(scene, [](const Live&) { return true; });
		for (auto& cloud : gClouds) {
			DropCloud(cloud, scene);
		}
		gClouds.clear();
		gCloudWait.clear();
		gParked.clear();
		std::lock_guard l{ gQueueLock };
		gQueue.clear();
	}

	bool IsRowLight(const RE::NiLight* a_light)
	{
		return a_light && std::string_view(a_light->name.c_str()) == kRowName;
	}

	std::size_t LiveRowLights() { return gLights; }
	std::size_t RowsMade() { return gMade; }
}
