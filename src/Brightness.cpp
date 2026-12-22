// RELight - Spell Lighting NG - SKSE plugin
// Copyright (C) 2026 izzydoingit
// GPL-3.0-or-later; see LICENSE and the notice at the top of main.cpp.
//
// Our own Brightness and Reach sliders. RE::Light's multiplier scales every RE::Light light in the game; these touch
// only this mod's lights (RE::Light's lights on objects our data names, our hand lights, spray lights and the lights of
// the beam and breath projectiles our `stream` lines name). Under inverse square lighting reach = sqrt(K * fade / cutoff - size²), so:
//     Brightness  scales fade and cutoff by one ratio  -> the peak moves, the reach is held
//     Reach       scales the radius, cutoff re-derived -> the reach moves, the peak is held
// RE::Light rewrites fade every frame on a light that flickers or pulses, so each light remembers the fade we last
// wrote; anything else it carries is a new base, so no slider ever scales a value we wrote. A hand light with Dynamic
// Lighting breathes or crackles here (Oscillate), and a light on an object an art pick recolors (`tint`) takes that
// color. Runs in the player update after the switches and before the fading module and the ground twins.
//
// (No Light colors or Fire / Frost / Shock color picks: every light keeps its own color; an art pick's tint still recolors.)
// The color is remembered like the fade: what RE::Light writes is the new base, what we wrote is never taken for one.
// A flesh spell's light where FleshFX's look wins (LightKit.h FleshFx) is drawn in FleshFX's hue at the strength of that base.
// The fading module (Fade*.cpp, Illuminated's) scales some of the same lights by charge and magicka right after this pass
// and after each enchantment effect's update; it reports each fade, reach, cutoff and color it writes (NoteFadeWrite and its
// kin), so its write is never taken for a new base here and the two never compound. A light it wrote before this pass first took
// it is given back whole first (Fade::GiveBackHeld). Lock order: the fading module's lock, the turn, then gSeenLock.

#include "EffectElements.h"
#include "Fade.h"
#include "GroundElement.h"
#include "Plugin.h"

namespace Plugin
{
	namespace
	{
		// keyed by the light, which Keep.cpp holds; ForgetSliderLights drops the row before the light is freed
		struct Seen
		{
			const HandFx*              fx{ nullptr };
			Pulse::Kind                kind{ Pulse::Kind::kNone };  // its spell's kind, for Realistic
			std::optional<RE::NiColor> tint;
			std::optional<RE::NiColor> chosen{};    // a spray's light: its spell's or staff's Choose Your Own Color pick, read each walk
			RE::FormID                 staff{ 0 };  // a spray's light: the staff that fired it, read once (staffRead), never the hand's later staff
			bool                       staffRead{ false };
			const RE::TESBoundObject*  from{ nullptr };  // the object its tint was read for: an art pick changed in the menu reads it again
			std::uint32_t              tintEpoch{ 0 };
			Strength                   strength{ Strength::kNone };  // by its object; an enchantment light's is asked each frame
			std::size_t                option{ kNone };              // the switch whose own strength it answers to; an enchantment light's is asked each frame
			GroundElement::Element     element{};                    // a ground spell's element, by its hazard's model: [Ground Effects]
			float                      base{ 0.0f };                 // the fade RE::Light last gave it
			float                      peak{ 0.0f };                 // the most it gave: held while Dynamic Lighting is off, if it flickers
			float                      rlPhase{ -1.0f };             // RE::Light's flicker phase (the point light's constAttenuation) last frame
			bool                       flickers{ false };            // RE::Light moved that phase: a flickering config, not a one-shot fade
			bool                       ours{ false };                // a hand light this plugin made: our re-dress moves its phase, RE::Light never flickers it
			bool                       outByUs{ false };             // culled here because its body went: it comes back if its body does
			bool                       spray{ false };               // a spray's or bolt's own light: a Choose Your Own Color pick colors it
			bool                       rebase{ true };               // its bases are still to be taken from the light: a new row, or ours just made or re-dressed
			bool                       described{ false };           // its object's tint, strength, option, element and spray are read
			float                      written{ -1.0f };             // the fade we last wrote
			float                      baseRadius{ 0.0f };           // the reach RE::Light last gave it
			float                      wroteRadius{ -1.0f };
			float                      baseCutoff{ -1.0f };  // the cutoff RE::Light (or its editor) last gave it
			float                      wroteCutoff{ -2.0f };
			std::array<float, 3>       phase{};
			RE::NiColor                baseDiffuse{};  // the color RE::Light (or the hand light) last gave it
			RE::NiColor                wroteDiffuse{ -1.0f, -1.0f, -1.0f };
			std::uint32_t              walked{ 0 };  // the frame this pass last took it: a promoted light can sit in both of the scene's lists
		};

		[[nodiscard]] bool SameColor(const RE::NiColor& a, const RE::NiColor& b) noexcept
		{
			return a.red == b.red && a.green == b.green && a.blue == b.blue;
		}

		// frames the scene is still walked after what can bring a light of ours: RE::Light may hang one a few frames after its 3D or art
		constexpr int    kSliderLooks = 30;
		std::atomic<int> gSliderLooks{ kSliderLooks };
		bool             gOursInScene = false;  // the last walk met a light of ours to visit again next frame (main thread only)

		// Dynamic Lighting on a hand light, as Let There Be Glow's Light Placer curves look:
		//   Pulse (a breathe): RE::Light's pulse - one phase advancing perSecond * dt * 5, a smooth swing of `intensity`.
		//   Flicker (a crackle): Light Placer's stepped fade - the light JUMPS between a high and a low level, twice a cycle,
		//   `intensity` deep. A random walk of smooth sines (RE::Light's flicker, the first version here) averaged out to about
		// 8% and read as static.
		[[nodiscard]] float Oscillate(Seen& a_s, float a_dt)
		{
			static std::minstd_rand                      rng{ 20260923 };
			static std::uniform_real_distribution<float> unit{ 0.0f, 1.0f };
			constexpr float                              tau = std::numbers::pi_v<float> * 2.0f;
			constexpr float                              kRatePerHz = 1.2566f;  // gen.RELIGHT_RATE_PER_HZ: perSecond back to cycles a second
			if (a_s.kind != Pulse::Kind::kNone && PulseRealistic()) {
				static const auto start = std::chrono::steady_clock::now();
				const double      seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
				return Pulse::Factor(a_s.kind, seconds, static_cast<std::uint32_t>(std::hash<const void*>{}(&a_s)));
			}
			if (!a_s.fx) {
				return 1.0f;  // no handfx line (an automatic hand light): steady unless Realistic gives its kind a shape
			}
			const auto& fx = *a_s.fx;
			if (!fx.flicker) {
				a_s.phase[0] = std::fmod(a_s.phase[0] + fx.perSecond * a_dt * 5.0f, tau);
				return (std::sin(a_s.phase[0]) + 1.0f) / 2.0f * fx.intensity + 1.0f - fx.intensity;
			}
			// phase[0]: time into this step; phase[1]: the level held; phase[2]: 1 while on a high step, 0 on a low one
			const float hold = 0.5f / (std::max)(fx.perSecond / kRatePerHz, 0.1f);
			a_s.phase[0] += a_dt;
			if (a_s.phase[1] <= 0.0f || a_s.phase[0] >= hold) {
				a_s.phase[0] = std::fmod(a_s.phase[0], hold);
				a_s.phase[2] = a_s.phase[2] > 0.5f ? 0.0f : 1.0f;
				const float dip = a_s.phase[2] > 0.5f ? 0.3f * unit(rng) : 0.6f + 0.4f * unit(rng);  // high steps near full, low near the bottom
				a_s.phase[1] = 1.0f - fx.intensity * dip;
			}
			return a_s.phase[1];
		}

		std::unordered_map<const RE::NiLight*, Seen> gSeen;
		std::mutex                                   gSeenLock;  // the fading module reports from the effect updates too
		std::mutex                                   gNewLock;
		std::atomic<bool>                            gNewAny{ false };  // a light was made since the last pass
		struct Made
		{
			RE::NiLight*  light{ nullptr };
			const HandFx* fx{ nullptr };
			Pulse::Kind   kind{ Pulse::Kind::kNone };
			bool          hand{ false };
			Dressed       dressed{};        // what its dress wrote (fade -1: none known)
			std::size_t   option{ kNone };  // a hand light: the option whose layer lights it
		};
		std::vector<Made> gNew;  // lights made since the last frame

		// The lights that are NOT ours, so the walk up to the reference and the data lookup are not repeated for each of them
		// every frame (main thread). A freed light's address can come back as another light, so each is remembered with its
		// name text and its parent, and asked again when either differs; RE::Light's enchantment lights are never cached here
		// (one becomes ours when its effect starts - Options.cpp finds those each frame).
		struct NotOurs
		{
			const void*   name{ nullptr };
			const void*   parent{ nullptr };
			std::uint32_t frame{ 0 };
		};
		std::unordered_map<const RE::NiLight*, NotOurs> gNotOurs;
		std::uint32_t                                   gFrame = 0;

		[[nodiscard]] bool KnownNotOurs(const RE::NiLight* a_light)
		{
			const auto it = gNotOurs.find(a_light);
			if (it == gNotOurs.end() || it->second.name != a_light->name.c_str() || it->second.parent != a_light->parent) {
				return false;
			}
			it->second.frame = gFrame;
			return true;
		}

		[[nodiscard]] const RE::TESBoundObject* BaseOf(RE::NiLight* a_light)
		{
			const auto* ref = ReferenceOf(a_light);
			return ref ? ref->GetBaseObject() : nullptr;
		}

		// no reference anywhere above it and not on her own skeletons (either view, as Illuminated's LeftBehind): the body it hung on
		// was taken away, a disabled caster's, and the light still lights the place he stood
		[[nodiscard]] bool OnGoneBody(RE::NiLight* a_light)
		{
			// ReferenceOf, not the user data alone: a wall on a plain NiNode root carries none and is no gone body (Options.cpp NotePlainRoot)
			if (ReferenceOf(a_light)) {
				return false;
			}
			const RE::NiAVObject* top = a_light;
			while (top->parent) {
				top = top->parent;
			}
			auto* player = RE::PlayerCharacter::GetSingleton();
			return !player || (top != player->Get3D(false) && top != player->Get3D(true));
		}

		// a spray's or (2.3) a bolt's light, however it was made: it hangs on a flame, cone or beam projectile that wears one of
		// our raised copies (or a spray record, where no copy could be made) - a beam's light is made where our hook does not
		// see it, so this walk is what brings it to the sliders
		[[nodiscard]] bool IsSprayProjectileLight(const RE::TESBoundObject* a_base)
		{
			const auto* proj = a_base ? a_base->As<RE::BGSProjectile>() : nullptr;
			return proj && (proj->IsFlamethrower() || proj->IsCone() || proj->IsBeam()) && IsSprayLight(proj->data.light);
		}

		[[nodiscard]] Strength StrengthOfBase(const RE::TESBoundObject* a_base)
		{
			if (a_base && a_base->Is(RE::FormType::Explosion)) {
				return Strength::kExplosions;
			}
			if (a_base && a_base->Is(RE::FormType::Hazard)) {
				return Strength::kGround;  // a spell left on the ground: a wall of fire, a storm, burning ground
			}
			return IsSprayProjectileLight(a_base) ? Strength::kStreams : Strength::kNone;
		}

		// a hazard's element: the game's own records' word first (EffectElements.h), its model's name where none says; any other object
		// is other
		[[nodiscard]] GroundElement::Element ElementOfBase(const RE::TESBoundObject* a_base)
		{
			const auto* hazard = a_base ? a_base->As<RE::BGSHazard>() : nullptr;
			const char* model = hazard ? hazard->GetModel() : nullptr;
			return model ? GroundElement::OfRecorded(model, EffectElements::Of(model)) : GroundElement::Element::kOther;
		}

		// RE::Light names every light it makes from a config "RL" + the node it hung it on. An enchantment light hangs on
		// the actor holding the weapon, so it is found by its shader instead (Options.cpp), or the sliders would not reach it
		[[nodiscard]] bool OursByObject(RE::NiLight* a_light, const RE::TESBoundObject* a_base)
		{
			if (IsSprayProjectileLight(a_base)) {
				return true;
			}
			return IsReLightLight(a_light) && (OptionOf(a_base) != kNone || EnchantOptionOf(a_light) != kNone);
		}

		// a_hue: a flesh spell's light under FleshFX (Options.cpp FleshHueOf) - drawn in that hue at the strength RE::Light gave it.
		// True when it must be visited next frame: a pulse, or something rewriting what this changes. A steady light keeps what it was
		// given; at 100 % a light RE::Light flickers needs nothing of ours
		[[nodiscard]] bool Apply(RE::NiLight* a_light, Seen& a_s, float a_scale, float a_reach, float a_dt, const RE::NiColor* a_hue)
		{
			auto& data = a_light->GetLightRuntimeData();
			// a hand light of ours has the bases DressHandLight gave it - fade, reach and cutoff - taken once: a later write (another
			// pass scaling it each frame) never becomes its base, or the next frame scales that again - the 3.0 white-out on ENB, x1.6
			// a frame; and readied at low magicka, the fading's first write would stay its reach for life
			const bool rebase = a_s.ours && a_s.rebase;
			a_s.rebase = false;
			const bool fadeRewritten = !a_s.ours && data.fade != a_s.written;
			if (a_s.ours ? rebase : fadeRewritten) {
				a_s.base = data.fade;  // written since we last touched it (or ours, just dressed): that is the new base
			}
			// the peak follows a rise at once and sinks slowly (kPeakSink a second) toward a lower base, so a lasting change in what
			// RE::Light gives (its own brightness slider, the reference's scale) is followed within seconds while a flicker's dips
			// (a fraction of a second) barely move it
			constexpr float kPeakSink = 0.02f;
			a_s.peak = a_s.base >= a_s.peak ? a_s.base : (std::max)(a_s.base, a_s.peak * (1.0f - kPeakSink * a_dt));
			const bool radiusRewritten = !a_s.ours && data.radius.x != a_s.wroteRadius;
			if (a_s.ours ? rebase : radiusRewritten) {
				a_s.baseRadius = data.radius.x;  // x and y are the reach, z is the size
			}
			// Dynamic Lighting off: an RE::Light light that flickers by its config is held at the most it reached. Only one that
			// flickers: RE::Light (7.6, everyFrame.h) writes a point light's attenuation phases only in its flicker / pulse branch,
			// so a phase that moved marks it; a one-shot fade (an explosion's or a rune's burst - 2.5's plain configs carry 349)
			// keeps fading as RE::Light draws it, never held at its brightest
			if (const auto* point = netimmerse_cast<RE::NiPointLight*>(a_light)) {
				if (!a_s.ours && a_s.rlPhase >= 0.0f && point->constAttenuation != a_s.rlPhase) {
					a_s.flickers = true;
				}
				a_s.rlPhase = point->constAttenuation;
			}
			const bool  dynamic = DynamicLightingThisSession();
			const float held = dynamic || !a_s.flickers ? a_s.base : a_s.peak;
			const bool  pulses = dynamic && (a_s.fx || (a_s.kind != Pulse::Kind::kNone && PulseRealistic()));
			// a hand light of ours is the game's casting light: another mod's dimmer on it (Baked Goods) keeps its share
			const float share = a_s.ours ? LightKit::ForeignDimShare(a_light) : 1.0f;
			const float fade = held * a_scale * (pulses ? Oscillate(a_s, a_dt) : 1.0f) * share;
			data.fade = fade;
			a_s.written = fade;
			const float radius = a_s.baseRadius * a_reach;
			const bool  moved = data.radius.x != radius;
			data.radius.x = radius;
			data.radius.y = radius;
			a_s.wroteRadius = radius;
			// off Community Shaders the drawn reach is the point light's attenuation, which the stated radius alone never moved
			// (Held.cpp SetPlainReach, measured): a steady RE::Light light is attenuated again; a flickering one is left alone - its
			// attenuation holds RE::Light's flicker phases - and so is a hand light of ours, which DressHandLight attenuates
			if (auto* point = moved && !InverseSquare() && !a_s.flickers && !a_s.ours ? netimmerse_cast<RE::NiPointLight*>(a_light) : nullptr) {
				const auto ambient = LightKit::Isl::Read(point);  // the call writes these two words, the ambient color off Community Shaders
				point->SetLightAttenuation(radius);
				LightKit::Isl::Write(point, ambient);
				a_s.rlPhase = point->constAttenuation;  // our write, never read as RE::Light's flicker
			}
			const bool colorRewritten = !SameColor(data.diffuse, a_s.wroteDiffuse);
			if (colorRewritten) {
				a_s.baseDiffuse = data.diffuse;  // RE::Light (or the hand light) gave it this color: the new base
			}
			// the player's own pick for the spell or staff that fired it wins over the art pick (black when it is Off)
			const RE::NiColor own = a_s.chosen ? *a_s.chosen : a_s.tint ? *a_s.tint :
			                                                              a_s.baseDiffuse;
			// every light keeps its own color, on Vanilla stronger (his 384, as Illuminated)
			const RE::NiColor color = VanillaLook(a_hue ? LightKit::FleshFx::Shown(*a_hue, own) : own);
			const bool        again = pulses || (fadeRewritten && (a_scale != 1.0f || !dynamic)) || (radiusRewritten && a_reach != 1.0f) ||
			                          (colorRewritten && !SameColor(color, a_s.baseDiffuse));
			data.diffuse = color;
			a_s.wroteDiffuse = color;
			// the cutoff follows the same rule, so an edit in RE::Light's editor sticks: a cutoff we did not write is the
			// new base; the reach it gives this frame's own fade is scaled by Reach, so a flickering light's reach flickers
			// with it at every setting, as at 100 % / 100 %.
			// Without Community Shaders' inverse square lighting these words are the ambient color (Plugin.h), so they are
			// neither read nor written - as Held.cpp and Streams.cpp
			if (!InverseSquare() || !Isl::On(a_light)) {
				return again;
			}
			const float current = Isl::Cutoff(a_light);
			if (a_s.ours ? rebase || a_s.baseCutoff < 0.0f : current != a_s.wroteCutoff) {
				a_s.baseCutoff = current;
			}
			// a base of exactly 1 leaves the cutoff to the shader: it is scaled from the cutoff the shader draws it at, and given back
			// as 1 at rest; a cutoff worked out stays under 1, which the shader would read as "none of its own"
			float cutoff = a_s.baseCutoff;
			if ((a_scale != 1.0f || a_reach != 1.0f) && a_s.baseCutoff > 0.0f && a_scale > 0.0f && fade > 0.0f) {
				const float made = Isl::DrawnCutoff(a_s.baseCutoff);
				const float factor = LightKit::ReachCutoffFactor(a_scale, a_reach, fade / a_scale, made, data.radius.z);
				if (a_s.baseCutoff != Isl::kUnsetCutoff || factor != 1.0f) {
					cutoff = std::clamp(made * factor, Isl::kLowestCutoff, Isl::kHighestCutoff);
				}
			}
			if (cutoff != current) {
				Isl::SetCutoff(a_light, cutoff, Isl::kLowestCutoff, cutoff == a_s.baseCutoff ? (std::max)(cutoff, Isl::kHighestCutoff) : Isl::kHighestCutoff);
			}
			a_s.wroteCutoff = Isl::Cutoff(a_light);
			return again;
		}
	}

	void RememberLight(RE::NiLight* a_light, const HandFx* a_fx, Pulse::Kind a_kind, bool a_hand, Dressed a_dressed, std::size_t a_option)
	{
		if (a_light) {
			KeepLight(a_light);
			std::lock_guard l{ gNewLock };
			gNew.push_back({ a_light, a_fx, a_kind, a_hand, a_dressed, a_option });
			gNewAny.store(true, std::memory_order_relaxed);
		}
	}

	void ForgetSliderLights(const GoneLights& a_gone)
	{
		{
			std::lock_guard l{ gNewLock };
			std::erase_if(gNew, [&](const Made& a_m) { return a_gone.contains(a_m.light); });
		}
		std::lock_guard l{ gSeenLock };
		std::erase_if(gSeen, [&](const auto& a_kv) { return a_gone.contains(a_kv.first); });
		std::erase_if(gNotOurs, [&](const auto& a_kv) { return a_gone.contains(a_kv.first); });
	}

	void NoteReachWrite(const RE::NiPointLight* a_light, float a_before, float a_after)
	{
		std::lock_guard l{ gSeenLock };
		// as NoteFadeWrite: only when the fading module started from the reach this pass wrote. Without it the two passes each
		// took the other's write for a new base whenever Reach was not 100% and the fading's reach was below full (a spell
		// hand with magicka spent), and the reach crept every frame until the fading's loop guard froze it
		if (const auto it = gSeen.find(a_light); it != gSeen.end() && it->second.wroteRadius == a_before) {
			it->second.wroteRadius = a_after;
		}
	}

	void NoteCutoffWrite(const RE::NiPointLight* a_light, float a_before, float a_after)
	{
		std::lock_guard l{ gSeenLock };
		// as NoteFadeWrite: the fading's cutoff is never taken here for the light's own (the cutoff block of Apply)
		if (const auto it = gSeen.find(a_light); it != gSeen.end() && it->second.wroteCutoff == a_before) {
			it->second.wroteCutoff = a_after;
		}
	}

	void NoteColorWrite(const RE::NiPointLight* a_light, const RE::NiColor& a_before, const RE::NiColor& a_after)
	{
		std::lock_guard l{ gSeenLock };
		const auto      it = gSeen.find(a_light);
		if (it == gSeen.end() || it->second.walked == 0) {
			return;  // its first walk has the fading module give the light back whole
		}
		// a color neither pass wrote is its owner's (a hand light dressed again), met by the fading first: the base the next walk would have taken
		if (!SameColor(it->second.wroteDiffuse, a_before)) {
			it->second.baseDiffuse = a_before;
		}
		it->second.wroteDiffuse = a_after;
	}

	void NoteFadeWrite(const RE::NiPointLight* a_light, float a_before, float a_after)
	{
		std::lock_guard l{ gSeenLock };
		// only when the fading module started from the fade this pass wrote (Illuminated measured why: noting
		// every write froze steady lights this pass had never scaled at full strength)
		if (const auto it = gSeen.find(a_light); it != gSeen.end() && it->second.written == a_before) {
			it->second.written = a_after;
		}
	}

	std::vector<std::string> SliderWalkLights()
	{
		std::vector<std::string> names;
		auto*                    ssn = LightKit::Scene();
		if (!ssn) {
			return names;
		}
		const auto      turn = LightKit::Turn();
		std::lock_guard l{ gSeenLock };
		const auto      note = [&](RE::BSLight* a_light) {
			if (a_light && a_light->light && gSeen.contains(a_light->light.get())) {
				const auto* base = BaseOf(a_light->light.get());
				auto*       light = a_light->light.get();
				names.push_back(std::format("{} on {:08X}{}{} fade {:.2f}", light->name.c_str(), base ? base->GetFormID() : 0, light->GetAppCulled() ? " culled" : "",
					ReferenceOf(light) ? "" : " no reference", light->GetLightRuntimeData().fade));
			}
		};
		for (const auto& bsLight : ssn->GetRuntimeData().activeLights) {
			note(bsLight.get());
		}
		for (const auto& bsLight : ssn->GetRuntimeData().activeShadowLights) {
			note(bsLight.get());
		}
		return names;
	}

	void NoteSliderLook() noexcept
	{
		gSliderLooks.store(kSliderLooks, std::memory_order_relaxed);
	}

	void UpdateBrightness(float a_delta)
	{
		static std::vector<Made> made;  // main thread; its storage and gNew's are swapped back and forth, never reallocated
		made.clear();
		if (gNewAny.load(std::memory_order_relaxed)) {
			std::lock_guard l{ gNewLock };
			made.swap(gNew);
			gNewAny.store(false, std::memory_order_relaxed);
		}
		if (!made.empty()) {
			std::lock_guard l{ gSeenLock };
			for (const auto& m : made) {
				auto& s = gSeen[m.light];
				s.fx = m.fx;
				if (m.hand) {
					s.described = true;  // a hand light answers to its hand's option, never its object's
					s.ours = true;
					s.flickers = false;
					s.option = m.option;
					// made or re-dressed: what its dress wrote is its base - a pass that scaled it before this list came round (the
					// fading module, the frame it was made) is never baked in; nothing known: its values now (rebase)
					s.rebase = !(m.dressed.fade >= 0.0f);
					if (!s.rebase) {
						s.base = m.dressed.fade;
						s.baseRadius = m.dressed.radius;
						s.baseCutoff = m.dressed.cutoff;
					}
				}
				if (m.kind != Pulse::Kind::kNone) {
					s.kind = m.kind;
				}
				// the walk may have met a hand light before its task handed it here, and cached it as not ours for good
				gNotOurs.erase(m.light);
			}
		}
		auto* ssn = LightKit::Scene();
		if (!ssn) {
			return;
		}
		// asleep: the last walk met no light of ours and nothing that can bring one has happened since. RE::Light announces none it hangs,
		// so what can hang one wakes the walk: a 3D's load, an art's start, a draw, her cell, a load (NoteSweep)
		if (!made.empty()) {
			NoteSliderLook();
		}
		int looks = gSliderLooks.load(std::memory_order_relaxed);
		if (looks <= 0 && !gOursInScene) {
			return;
		}
		const LightKit::Cost::Pass pass{ 11, "brightness" };
		if (looks > 0) {
			gSliderLooks.compare_exchange_strong(looks, looks - 1, std::memory_order_relaxed);  // a note in between keeps its count
		}
		++gFrame;
		const float dt = std::clamp(a_delta, 0.0f, 0.25f);
		bool        ours = false;
		const float scale = Brightness() * VanillaStrength();
		const float reach = Reach();
		const auto  epoch = TintEpoch();
		const auto  visit = [&](RE::BSLight* a_bsLight) {
			if (!a_bsLight || !a_bsLight->light) {
				return;
			}
			auto* niLight = a_bsLight->light.get();
			// gNotOurs is the main thread's alone (this pass and the Keep sweep), so it is read with no lock
			// a row light hangs under a spray / bolt (so it would read as ours) but Rows.cpp draws it whole every frame, the
			// sliders included: scaled here too it would take them twice and lose its cutoff
			if (KnownNotOurs(niLight) || IsRowLight(niLight)) {
				return;
			}
			// looked up before the locks: only this thread adds or drops a row
			auto        it = gSeen.find(niLight);
			const auto* object = it == gSeen.end() ? BaseOf(niLight) : nullptr;
			if (it == gSeen.end() && !OursByObject(niLight, object)) {
				// only OUR lights are remembered; the others are remembered as not ours. One whose reference has no base yet (its 3D still
				// loading) is not cached: it may turn out ours
				if (object && !IsEnchantLight(niLight)) {
					gNotOurs.insert_or_assign(niLight, NotOurs{ niLight->name.c_str(), niLight->parent, gFrame });
				}
				return;
			}
			// a light whose values are still to be taken (rebase) may carry the fading's or an item's writes: they find it in the hand, this walk
			// only once the scene lists it. It is given back whole, their lock held until it is taken here, or an effect's update could write it
			// again in between; they write it again right after this pass
			const bool                   untaken = it == gSeen.end() || it->second.walked == 0 || it->second.rebase;
			std::unique_lock<std::mutex> fading;
			if (untaken) {
				fading = Fade::Writing();
			}
			const auto turn = LightKit::Turn();
			if (untaken) {
				// before gSeenLock, which its reports take
				Fade::GiveBackHeld(netimmerse_cast<RE::NiPointLight*>(niLight));
			}
			// gSeenLock is taken per light, not across the walk: the fading module's NoteFadeWrite (the effect updates)
			// never waits for the whole pass (the re-score's RELight issue 2); the turn first (LightKit.h's order)
			std::lock_guard l{ gSeenLock };
			if (it == gSeen.end()) {
				gNotOurs.erase(niLight);
				// a spray's or bolt's light made where our hook did not dress it moves with its projectile all the same: the
				// moving-light mark, so RE::Light's flicker prevention lets it reach every surface (Streams.cpp DressStreamLight)
				if (IsSprayProjectileLight(object)) {
					niLight->fadeAmount = kMovingLightMark;
				}
				KeepLight(niLight);
				it = gSeen.emplace(niLight, Seen{ .tint = TintOf(object), .from = object, .tintEpoch = epoch, .strength = StrengthOfBase(object), .option = OptionOf(object), .element = ElementOfBase(object) }).first;
				it->second.spray = IsSprayProjectileLight(object);
				it->second.described = true;
			} else if (!it->second.described) {
				// a light its hook's task handed over before any walk met it: its object's data now, the bases its dress wrote kept;
				// a reference with no base yet (its 3D still loading) is read again on the next walk
				if (const auto* base = BaseOf(niLight)) {
					auto& s = it->second;
					s.tint = TintOf(base);
					s.from = base;
					s.tintEpoch = epoch;
					s.strength = StrengthOfBase(base);
					s.option = OptionOf(base);
					s.element = ElementOfBase(base);
					s.spray = IsSprayProjectileLight(base);
					s.described = true;
				}
			} else if (it->second.tintEpoch != epoch && it->second.from) {
				it->second.tint = TintOf(it->second.from);
				it->second.tintEpoch = epoch;
			}
			// in both lists: taken once, or its flicker would run at twice its speed
			if (std::exchange(it->second.walked, gFrame) == gFrame) {
				return;
			}
			if (it->second.spray) {
				const auto* ref = ReferenceOf(niLight);
				const auto* proj = ref && !it->second.staffRead ? ref->As<RE::Projectile>() : nullptr;
				// read once it has been fired: a light met before its spell or staff is set reads again on the next walk
				if (proj && (proj->GetProjectileRuntimeData().spell || proj->GetProjectileRuntimeData().weaponSource)) {
					it->second.staffRead = true;
					it->second.staff = FiredStaff(ref);
				}
				it->second.chosen = FiredChoice(ref, it->second.staff);
			}
			// a light of ours left on a body the game has taken away goes out with it: the caster's 3D slot wakes this walk when he goes
			if (OnGoneBody(niLight)) {
				if (!niLight->GetAppCulled()) {
					niLight->SetAppCulled(true);
					it->second.outByUs = true;
				}
				return;
			}
			// its body back (a 3D reset): a light we put out goes to whoever decides it now - an option's light to its switch (held out while off,
			// given back when on), a hand light shown only with hand lights on (they show it again when turned on); the game re-culls a casting light
			if (std::exchange(it->second.outByUs, false)) {
				const auto option = IsEnchantLight(niLight) ? EnchantOptionOf(niLight) : OptionOf(BaseOf(niLight));
				if (option != kNone) {
					AdoptOptionLights(option, { RE::NiPointer<RE::NiLight>(niLight) });
				} else if (!AllLightsOff() && !WantedDark(niLight) && (!it->second.ours || HandLightsOn())) {
					LightKit::ShowAgain(niLight);
				}
			}
			const bool enchant = IsEnchantLight(niLight);
			const auto kind = enchant ? EnchantStrengthOf(niLight) : it->second.strength;
			// a ground spell's light: its element's strength and reach on top ([Ground Effects], GroundElement.h)
			const bool  ground = kind == Strength::kGround;
			const float groundStrength = ground ? GroundElement::StrengthOf(it->second.element) : 1.0f;
			const float groundReach = ground ? GroundElement::ReachOf(it->second.element) : 1.0f;
			// its switch's own strength on the Configs page (1 for the kinds' switches, whose kind is taken above)
			const float own = OptionStrengthOf(enchant ? EnchantOptionOf(niLight) : it->second.option);
			const bool  again = Apply(niLight, it->second, scale * StrengthOf(kind) * groundStrength * own, reach * groundReach, dt, enchant ? FleshHueOf(niLight) : nullptr);
			// a hidden light keeps no walk awake (a casting light the game keeps culled while its spell stays selected):
			// a draw or an art's start wakes the walk when it shows
			ours = ours || (again && !niLight->GetAppCulled());
		};
		const auto& lists = ssn->GetRuntimeData();
		for (const auto& bsLight : lists.activeLights) {
			visit(bsLight.get());
		}
		// a shadow-casting light (her hand lights with the Bottled shadow download) sits in a list of its own
		for (const auto& bsLight : lists.activeShadowLights) {
			visit(bsLight.get());
		}
		gOursInScene = ours;
		// a light not seen for a few seconds has left the scene: let it go from the cache
		constexpr std::uint32_t kForget = 300;
		if (gFrame % kForget == 0) {
			std::erase_if(gNotOurs, [](const auto& a_kv) { return gFrame - a_kv.second.frame > kForget; });
		}
	}
}
