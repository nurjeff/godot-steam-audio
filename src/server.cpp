#include "server.hpp"
#include "godot_cpp/classes/dir_access.hpp"
#include "godot_cpp/classes/engine.hpp"
#include "godot_cpp/classes/file_access.hpp"
#include "godot_cpp/classes/project_settings.hpp"
#include "godot_cpp/classes/time.hpp"
#include "godot_cpp/core/class_db.hpp"
#include "godot_cpp/core/memory.hpp"
#include "godot_cpp/variant/callable_method_pointer.hpp"
#include "phonon.h"
#include "config.hpp"
#include "geometry_common.hpp"
#include "player.hpp"
#include "reverb_eq.hpp"
#include "probes.hpp"
#include "server_init.hpp"
#include "steam_audio.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <godot_cpp/variant/utility_functions.hpp>

static float ms_since(std::chrono::steady_clock::time_point from) {
	return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - from).count();
}

namespace {
struct ScopedTimer {
	std::atomic<float> &out;
	std::chrono::steady_clock::time_point from = std::chrono::steady_clock::now();
	explicit ScopedTimer(std::atomic<float> &p_out) : out(p_out) {}
	~ScopedTimer() { out.store(ms_since(from)); }
};
} // namespace

// How far a source may be from where its kept reflections were simulated and still play them.
static constexpr float kReflReuseDistance = 1.0f;

static bool near_kept_reflections(const LocalSteamAudioState *ls) {
	const IPLVector3 &a = ls->sim_coords.origin;
	const IPLVector3 &b = ls->refl_output_pos;
	const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
	return dx * dx + dy * dy + dz * dz <= kReflReuseDistance * kReflReuseDistance;
}

// Only while the reflection thread is parked: it reads the inputs.
static void clear_reflection_inputs(LocalSteamAudioState *ls) {
	if (!ls->refl_in_sim) {
		return;
	}
	if (ls->src.refl_src != nullptr) {
		IPLSimulationInputs inputs{};
		iplSourceSetInputs(ls->src.refl_src, IPL_SIMULATIONFLAGS_REFLECTIONS, &inputs);
	}
	ls->refl_in_sim = false;
}

// No flags: the direct simulator skips its occlusion and transmission rays.
static void clear_direct_inputs(LocalSteamAudioState *ls) {
	ls->direct_fresh.store(false);
	if (!ls->direct_in_sim) {
		return;
	}
	IPLSimulationInputs inputs{};
	iplSourceSetInputs(ls->src.direct_src, IPL_SIMULATIONFLAGS_DIRECT, &inputs);
	ls->direct_in_sim = false;
}

// Steam Audio traces transmission along the one line to the source's centre (direct_simulator.cpp)
// and reports full transmission once nothing is on it, however much of the source the volumetric
// occlusion still finds hidden. The direct sound is occlusion + (1 - occlusion) * transmission, so
// it jumped from muffled to clear in one tick wherever that line crossed an edge: a stair rail, a
// floor's lip, a door frame. The hidden part keeps what the last occluder on the line let through
// until all of the source is in view.
static void hold_transmission(LocalSteamAudioState *ls, IPLDirectEffectParams &direct) {
	bool line_clear = true;
	for (int i = 0; i < IPL_NUM_BANDS; i++) {
		line_clear = line_clear && direct.transmission[i] >= 1.0f;
	}
	if (!line_clear) {
		for (int i = 0; i < IPL_NUM_BANDS; i++) {
			ls->held_transmission[i] = direct.transmission[i];
		}
	} else if (direct.occlusion < 1.0f) {
		for (int i = 0; i < IPL_NUM_BANDS; i++) {
			direct.transmission[i] = ls->held_transmission[i];
		}
	}
}

void SteamAudioServer::tick() {
	if (Engine::get_singleton()->is_editor_hint()) {
		return;
	}
	if (!self->is_global_state_init.load()) {
		// Whether a config or listener exists cannot be answered from an edited scene, so it is
		// answered here instead, once, when a source is actually waiting on one.
		if (!self->has_warned_no_config && !self->local_states.empty()) {
			self->has_warned_no_config = true;
			UtilityFunctions::push_warning(
					"[godot-steam-audio] A SteamAudioPlayer is in the tree but Steam Audio has not started. "
					"Add exactly one SteamAudioConfig to the scene tree.");
		}
		return;
	}
	std::lock_guard<std::mutex> tick_lock(self->tick_mux);
	ScopedTimer tick_timer(self->stat_tick_ms);
	flush_direct_sources();
	if (!is_refl_thread_processing.load()) {
		release_dropped_sources();
	}
	if (self->listener == nullptr || !self->listener->is_inside_tree()) {
		if (!self->has_warned_no_listener && !self->local_states.empty()) {
			self->has_warned_no_listener = true;
			UtilityFunctions::push_warning(
					"[godot-steam-audio] A SteamAudioPlayer is playing but there is no SteamAudioListener in "
					"the tree, so nothing is being simulated. Add one, usually under the Camera3D.");
		}
		return;
	}
	self->has_warned_no_listener = false;

	SteamAudio::log(SteamAudio::log_debug, "tick");

	// Steam Audio: "This function cannot be called concurrently with any simulation functions."
	// The worker (reflections and pathing) is only ever started at the end of this function, on
	// this same thread, so observing it idle here means it stays idle for the rest of the window.
	const bool worker_idle = !is_refl_thread_processing.load();
	if (worker_idle) {
		flush_scene_changes();
		flush_probe_batches();
	}

	const Transform3D listener_transform = listener->get_global_transform();
	const IPLCoordinateSpace3 listener_coords = ipl_coords_from(listener_transform);
	const Vector3 listener_position = listener_transform.origin;
	{
		std::lock_guard<std::mutex> lock(global_state.listener_mux);
		global_state.listener_coords = listener_coords;
	}

	for (auto ls : local_states) {
		AudioStreamPlayer3D *player = ls->src.player;
		ls->sim_audible = false;
		if (player == nullptr || !player->is_inside_tree() || !player->is_playing() || !ls->direct_added) {
			clear_direct_inputs(ls);
			ls->loudness = 0.0f;
			continue;
		}
		ls->volume_linear = float(UtilityFunctions::db_to_linear(player->get_volume_db()));
		const Transform3D transform = player->get_global_transform();
		ls->sim_distance = transform.origin.distance_to(listener_position);
		// Godot mixes nothing of a player past its max_distance, so nothing there is traced either.
		const float max_distance = player->get_max_distance();
		if (max_distance > 0.0f && ls->sim_distance > max_distance) {
			clear_direct_inputs(ls);
			ls->loudness = 0.0f;
			continue;
		}
		ls->sim_audible = true;
		ls->sim_coords = ipl_coords_from(transform);
		if (!ls->refl_in_sim && ls->refl_in_range.load() && !near_kept_reflections(ls)) {
			ls->refl_in_range.store(false);
		}
		ls->sim_direction = iplCalculateRelativeDirection(global_state.ctx, ls->sim_coords.origin,
				listener_coords.origin, listener_coords.ahead, listener_coords.up);

		IPLSimulationInputs inputs{};
		inputs.flags = IPL_SIMULATIONFLAGS_DIRECT;
		inputs.distanceAttenuationModel = distance_model(ls);
		inputs.airAbsorptionModel.type = ls->cfg.air_absorption_model_type;
		inputs.airAbsorptionModel.coefficients[0] = ls->cfg.air_absorption_low;
		inputs.airAbsorptionModel.coefficients[1] = ls->cfg.air_absorption_mid;
		inputs.airAbsorptionModel.coefficients[2] = ls->cfg.air_absorption_high;
		inputs.source = ls->sim_coords;
		inputs.occlusionType = IPL_OCCLUSIONTYPE_VOLUMETRIC;
		inputs.occlusionRadius = ls->cfg.occ_radius;
		inputs.numOcclusionSamples = ls->cfg.occ_samples;
		inputs.numTransmissionRays = ls->cfg.transm_rays;
		int flags = 0;
		if (ls->cfg.is_air_absorp_on) {
			flags |= IPL_DIRECTSIMULATIONFLAGS_AIRABSORPTION;
		}
		if (ls->cfg.is_dist_attn_on) {
			flags |= IPL_DIRECTSIMULATIONFLAGS_DISTANCEATTENUATION;
		}
		if (ls->cfg.is_occlusion_on) {
			flags |= IPL_DIRECTSIMULATIONFLAGS_OCCLUSION | IPL_DIRECTSIMULATIONFLAGS_TRANSMISSION;
		}
		if (ls->cfg.is_directivity_on) {
			inputs.directivity.dipoleWeight = ls->cfg.dipole_weight;
			inputs.directivity.dipolePower = ls->cfg.dipole_power;
			flags |= IPL_DIRECTSIMULATIONFLAGS_DIRECTIVITY;
		}
		inputs.directFlags = static_cast<IPLDirectSimulationFlags>(flags);
		iplSourceSetInputs(ls->src.direct_src, IPL_SIMULATIONFLAGS_DIRECT, &inputs);
		ls->direct_in_sim = true;
	}

	IPLSimulationSharedInputs shared_inputs{};
	shared_inputs.listener = listener_coords;
	iplSimulatorSetSharedInputs(global_state.direct_sim, IPL_SIMULATIONFLAGS_DIRECT, &shared_inputs);
	// While the worker rebuilds the scene for geometry that moved, no ray may be traced: the
	// last results stand for those few milliseconds.
	std::unique_lock<std::mutex> trace(scene_trace_mux, std::try_to_lock);
	if (trace.owns_lock()) {
		ScopedTimer direct_timer(stat_direct_ms);
		iplSimulatorRunDirect(global_state.direct_sim);
	}

	for (auto ls : local_states) {
		if (!ls->sim_audible || !trace.owns_lock()) {
			continue;
		}
		IPLSimulationOutputs outputs{};
		iplSourceGetOutputs(ls->src.direct_src, IPL_SIMULATIONFLAGS_DIRECT, &outputs);
		if (ls->cfg.is_occlusion_on) {
			hold_transmission(ls, outputs.direct);
		}
		ls->loudness = ls->volume_linear * (ls->cfg.is_dist_attn_on ? outputs.direct.distanceAttenuation : 1.0f);
		{
			std::lock_guard<std::mutex> lock(ls->direct_mux);
			ls->direct_outputs = outputs.direct;
			ls->hrtf_direction = ls->sim_direction;
		}
		ls->direct_fresh.store(true);
		const IPLDirectEffectParams &d = outputs.direct;
		float reach = 1.0f;
		if (ls->cfg.is_occlusion_on) {
			const float through = (d.transmission[0] + d.transmission[1] + d.transmission[2]) / 3.0f;
			reach = d.occlusion + (1.0f - d.occlusion) * through;
		}
		// A path stands in for the hidden part; reverb can carry a source the direct line does not.
		if (ls->path_active.load()) {
			reach += (1.0f - d.occlusion) * std::max(ls->path_sh.empty() ? 0.0f : ls->path_sh[0] / 0.28209479f, 0.0f);
		}
		if (ls->refl_in_range.load()) {
			reach = std::max(reach, 0.3f * ls->cfg.reflection_mix);
		}
		ls->audibility = ls->loudness * reach;
	}
	if (trace.owns_lock()) {
		trace.unlock();
	}
	assign_voices();
	if (trace.try_lock()) {
		scout(listener_coords.origin);
		trace.unlock();
	}

	if (!worker_idle) {
		SteamAudio::log(SteamAudio::log_debug, "tick: done, worker busy");
		return;
	}

	// The worker's last pass is complete: take its results, then hand it the next one.
	harvest_pathing();
	harvest_reflections();
	const int num_path_srcs = set_pathing_inputs();
	const int num_refl_srcs = set_reflection_inputs();
	const int num_leak_srcs = set_leak_inputs(Time::get_singleton()->get_ticks_msec());
	stat_path_srcs.store(num_path_srcs);
	stat_refl_srcs.store(num_refl_srcs);

	// Nothing wants either, so the worker is not woken at all. That keeps the ray tracer off the
	// CPU when the features are unused and leaves the scene free to be mutated without waiting.
	bool moved = false;
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		moved = !pending_dynamic_transforms.empty();
	}
	if (num_path_srcs == 0 && num_refl_srcs == 0 && !moved) {
		worker_runs_leak = false;
		return;
	}
	// What comes through a partition is diffuse and changes slowly; a pass costs most of a
	// reflection pass, so it runs every few.
	constexpr uint64_t leak_interval_ms = 100;
	const uint64_t leak_now = Time::get_singleton()->get_ticks_msec();
	// One that has nothing yet is being waited for: its sound plays without its room until then.
	const bool leak_waiting = std::any_of(local_states.begin(), local_states.end(), [](const LocalSteamAudioState *ls) { return ls->leak_in_sim && !ls->leak_in_range.load(); });
	const bool run_leak = num_refl_srcs > 0 && num_leak_srcs > 0 && (leak_waiting || leak_last_run == 0 || leak_now - leak_last_run >= leak_interval_ms);
	if (run_leak) {
		leak_last_run = leak_now;
		// Fewer rays than the listener's own: what comes through a partition is diffuse anyway.
		shared_inputs = IPLSimulationSharedInputs{};
		shared_inputs.listener = listener_coords;
		shared_inputs.listener.origin = proxy_pos;
		leak_input_epoch = proxy_epoch;
		shared_inputs.numRays = std::max(listener->get_num_refl_rays() / 4, 256);
		shared_inputs.numBounces = listener->get_num_refl_bounces();
		shared_inputs.duration = listener->get_refl_duration();
		shared_inputs.order = listener->get_refl_ambisonics_order();
		shared_inputs.irradianceMinDistance = listener->get_irradiance_min_dist();
		iplSimulatorSetSharedInputs(global_state.leak_sim, IPL_SIMULATIONFLAGS_REFLECTIONS, &shared_inputs);
	}
	if (num_refl_srcs > 0) {
		shared_inputs = IPLSimulationSharedInputs{};
		shared_inputs.listener = listener_coords;
		shared_inputs.numRays = listener->get_num_refl_rays();
		shared_inputs.numBounces = listener->get_num_refl_bounces();
		shared_inputs.duration = listener->get_refl_duration();
		shared_inputs.order = listener->get_refl_ambisonics_order();
		shared_inputs.irradianceMinDistance = listener->get_irradiance_min_dist();
		iplSimulatorSetSharedInputs(global_state.sim, IPL_SIMULATIONFLAGS_REFLECTIONS, &shared_inputs);
	}
	if (num_path_srcs > 0) {
		shared_inputs = IPLSimulationSharedInputs{};
		shared_inputs.listener = listener_coords;
		listener_nudge = !listener_nudge;
		shared_inputs.listener.origin.x += listener_nudge ? 0.001f : -0.001f;
		shared_inputs.pathingVisCallback = on_path_segment;
		shared_inputs.pathingUserData = self;
		path_listener = shared_inputs.listener.origin;
		iplSimulatorSetSharedInputs(global_state.sim, IPL_SIMULATIONFLAGS_PATHING, &shared_inputs);
	}
	{
		std::unique_lock<std::mutex> lock(refl_mux);
		worker_runs_reflections = num_refl_srcs > 0;
		worker_runs_pathing = num_path_srcs > 0;
		worker_runs_leak = run_leak;
		is_refl_thread_processing.store(true);
		cv.notify_one();
	}
	SteamAudio::log(SteamAudio::log_debug, "tick: done");
}

// The loudest max_voices sources at the listener get the effects; the rest, and any below
// kInaudible, play silently. A sound not simulated yet counts as loud, so its start is never lost.
// Like the other budgets, the ones in keep a 2x head start, so two about as loud do not swap.
void SteamAudioServer::assign_voices() {
	constexpr float kInaudible = 3.16e-4f; // -70 dB
	voice_candidates.clear();
	for (auto ls : local_states) {
		if (!ls->sim_audible) {
			ls->voice_virtual.store(false);
			continue;
		}
		float rank = ls->audibility;
		if (!ls->voice_virtual.load()) {
			rank *= 2.0f;
		}
		voice_candidates.emplace_back(rank, ls);
	}
	std::sort(voice_candidates.begin(), voice_candidates.end(),
			[](const auto &a, const auto &b) { return a.first > b.first; });
	const size_t room = size_t(std::max(SteamAudioConfig::max_num_voices, 1));
	// A source goes silent only once it has been out for this long: what it carries (a path found,
	// a slot won) changes from pass to pass, and a voice that flickered with it cut in and out.
	constexpr uint64_t out_before_virtual_ms = 1000;
	const uint64_t now = Time::get_singleton()->get_ticks_msec();
	int virtual_voices = 0;
	for (size_t i = 0; i < voice_candidates.size(); i++) {
		LocalSteamAudioState *ls = voice_candidates[i].second;
		const bool out = i >= room || ls->audibility < kInaudible;
		if (!out) {
			ls->voice_out_since = 0;
		} else if (ls->voice_out_since == 0) {
			ls->voice_out_since = now;
		}
		const bool is_virtual = out && now - ls->voice_out_since >= out_before_virtual_ms;
		ls->voice_virtual.store(is_virtual);
		virtual_voices += is_virtual ? 1 : 0;
	}
	stat_virtual_voices.store(virtual_voices);
}

// Same curve for every simulation of a source, so its reflections and paths fall off as its
// direct sound does.
IPLDistanceAttenuationModel SteamAudioServer::distance_model(const LocalSteamAudioState *ls) {
	IPLDistanceAttenuationModel model{};
	model.type = IPL_DISTANCEATTENUATIONTYPE_INVERSEDISTANCE;
	model.minDistance = ls->cfg.min_attn_dist;
	return model;
}

IPLSimulationInputs SteamAudioServer::reflection_inputs(const LocalSteamAudioState *ls) {
	IPLSimulationInputs inputs{};
	inputs.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
	inputs.source = ls->sim_coords;
	inputs.distanceAttenuationModel = distance_model(ls);
	// Zero here means "scale the simulated reverb to nothing", which left parametric and
	// hybrid reverb silent.
	inputs.reverbScale[0] = 1.0f;
	inputs.reverbScale[1] = 1.0f;
	inputs.reverbScale[2] = 1.0f;
	inputs.hybridReverbTransitionTime = kHybridTransitionSeconds;
	inputs.hybridReverbOverlapPercent = 0.25f;
	return inputs;
}

IPLReflectionEffect SteamAudioServer::create_reflection_effect(IPLReflectionEffectType type) {
	const int rate = global_state.audio_cfg.samplingRate;
	IPLReflectionEffectSettings settings{};
	settings.type = type;
	settings.numChannels = ambisonic_channels_from(SteamAudioConfig::max_ambisonics_order);
	if (type == IPL_REFLECTIONEFFECTTYPE_HYBRID) {
		// The hybrid impulse response is silent past the transition, where the parametric tail takes
		// over, so its convolution only needs that much: half the work of the full duration.
		settings.irSize = int(std::ceil(kHybridTransitionSeconds * float(rate)));
	} else if (type == IPL_REFLECTIONEFFECTTYPE_CONVOLUTION) {
		settings.irSize = int(SteamAudioConfig::max_refl_duration * float(rate));
	} else {
		settings.irSize = global_state.audio_cfg.frameSize;
	}
	IPLReflectionEffect effect = nullptr;
	if (iplReflectionEffectCreate(global_state.ctx, &global_state.audio_cfg, &settings, &effect) != IPL_STATUS_SUCCESS) {
		effect = nullptr;
	}
	return effect;
}

IPLReflectionEffect SteamAudioServer::make_reflection_effect(IPLReflectionEffectType type) {
	{
		std::lock_guard<std::mutex> lock(spare_mux);
		auto spare = std::find_if(spare_effects.begin(), spare_effects.end(), [type](const auto &s) { return s.first == type; });
		if (spare != spare_effects.end()) {
			IPLReflectionEffect effect = spare->second;
			spare_effects.erase(spare);
			return effect;
		}
	}
	return create_reflection_effect(type);
}

constexpr size_t kSpareSources = 6;
constexpr size_t kSpareEffects = 8;

static IPLSource create_reflection_source(IPLSimulator sim) {
	IPLSourceSettings cfg{};
	cfg.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
	IPLSource source = nullptr;
	return iplSourceCreate(sim, &cfg, &source) == IPL_STATUS_SUCCESS ? source : nullptr;
}

// Worker, after a pass.
void SteamAudioServer::refill_spares() {
	const auto refill_sources = [this](IPLSimulator sim, std::vector<SpareSource> &spares) {
		size_t have = 0;
		{
			std::lock_guard<std::mutex> lock(spare_mux);
			have = spares.size();
		}
		for (; sim != nullptr && have < kSpareSources; have++) {
			IPLSource source = create_reflection_source(sim);
			if (source == nullptr) {
				return;
			}
			std::lock_guard<std::mutex> lock(spare_mux);
			spares.push_back({ source, false });
		}
	};
	refill_sources(global_state.sim, spare_refl_sources);
	refill_sources(global_state.leak_sim, spare_leak_sources);
	const IPLReflectionEffectType type = SteamAudioConfig::reflection_type;
	size_t have = 0;
	{
		std::lock_guard<std::mutex> lock(spare_mux);
		have = size_t(std::count_if(spare_effects.begin(), spare_effects.end(), [type](const auto &s) { return s.first == type; }));
	}
	for (; have < kSpareEffects; have++) {
		IPLReflectionEffect effect = create_reflection_effect(type);
		if (effect == nullptr) {
			return;
		}
		std::lock_guard<std::mutex> lock(spare_mux);
		spare_effects.emplace_back(type, effect);
	}
}

// Game thread, worker idle; the caller commits the simulator if the source was added.
IPLSource SteamAudioServer::take_source(IPLSimulator sim, std::vector<SpareSource> &spares, bool &added) {
	SpareSource spare{ nullptr, false };
	{
		std::lock_guard<std::mutex> lock(spare_mux);
		if (!spares.empty()) {
			spare = spares.back();
			spares.pop_back();
		}
	}
	if (spare.source == nullptr) {
		spare.source = create_reflection_source(sim);
	}
	if (spare.source != nullptr && !spare.added) {
		iplSourceAdd(spare.source, sim);
		added = true;
	}
	return spare.source;
}

// Game thread, worker idle; the caller commits the simulator.
void SteamAudioServer::recycle_source(IPLSimulator sim, std::vector<SpareSource> &spares, IPLSource &source) {
	IPLSimulationInputs none{};
	iplSourceSetInputs(source, IPL_SIMULATIONFLAGS_REFLECTIONS, &none);
	{
		std::lock_guard<std::mutex> lock(spare_mux);
		if (spares.size() < 2 * kSpareSources) {
			spares.push_back({ source, true });
			source = nullptr;
			return;
		}
	}
	iplSourceRemove(source, sim);
	iplSourceRelease(&source);
	source = nullptr;
}

// Game thread, the mix no longer using it.
void SteamAudioServer::recycle_effect(IPLReflectionEffect &effect, IPLReflectionEffectType type) {
	if (effect == nullptr) {
		return;
	}
	{
		std::lock_guard<std::mutex> lock(spare_mux);
		if (spare_effects.size() < 2 * kSpareEffects) {
			iplReflectionEffectReset(effect);
			spare_effects.emplace_back(type, effect);
			effect = nullptr;
			return;
		}
	}
	iplReflectionEffectRelease(&effect);
}

void SteamAudioServer::release_spares() {
	for (auto &spare : spare_effects) {
		iplReflectionEffectRelease(&spare.second);
	}
	spare_effects.clear();
	const auto release = [](std::vector<SpareSource> &spares, IPLSimulator sim) {
		for (SpareSource &spare : spares) {
			if (spare.added) {
				iplSourceRemove(spare.source, sim);
			}
			iplSourceRelease(&spare.source);
		}
		spares.clear();
	};
	release(spare_refl_sources, global_state.sim);
	release(spare_leak_sources, global_state.leak_sim);
}

// Worker idle. Never blocks on the audio thread: a pass without fresh impulse responses is
// better than a stall behind a convolution. A source that stopped keeps its last outputs: a
// footstep after standing still, or a door used again, has its reverb from the first sample
// instead of playing dry until its next pass.
void SteamAudioServer::harvest_reflections() {
	if (!global_state.refl_ir_lock.try_lock()) {
		return;
	}
	if (worker_runs_leak) {
		leak_output_epoch = leak_input_epoch;
	}
	if (!proxy_active) {
		leak_output_epoch = proxy_epoch;
	}
	update_leak_mute();
	for (auto ls : local_states) {
		// The leak pass runs every few cycles; between them a source keeps what it last had.
		if (ls->src.leak_src == nullptr || !ls->leak_in_sim) {
			ls->leak_in_range.store(false);
		} else if (worker_runs_leak) {
			IPLSimulationOutputs outputs{};
			iplSourceGetOutputs(ls->src.leak_src, IPL_SIMULATIONFLAGS_REFLECTIONS, &outputs);
			ls->leak_outputs = outputs.reflections;
			ls->leak_in_range.store(true);
		}
		if (ls->src.refl_src == nullptr || ls->refl_swap_at != 0) {
			ls->refl_in_range.store(false);
			continue;
		}
		const bool playing = ls->src.player != nullptr && ls->src.player->is_inside_tree() && ls->src.player->is_playing();
		if (!playing) {
			continue;
		}
		// Not simulated last pass: what the simulator holds is from where it last was.
		if (!ls->refl_in_sim) {
			if (!near_kept_reflections(ls)) {
				ls->refl_in_range.store(false);
			}
			continue;
		}
		IPLSimulationOutputs outputs{};
		iplSourceGetOutputs(ls->src.refl_src, IPL_SIMULATIONFLAGS_REFLECTIONS, &outputs);
		ls->refl_outputs = outputs.reflections;
		ls->refl_output_pos = ls->refl_input_pos;
		ls->refl_output_epoch = ls->refl_input_epoch;
		ls->update_ear_mute();
		ls->reverb_time.store(outputs.reflections.reverbTimes[1]);
		ls->refl_in_range.store(true);
	}
	global_state.refl_ir_lock.unlock();
}

// Worker idle. The simulator only has room for max_reflection_sources, so the loudest at the
// listener (volume times distance attenuation) get it. Sources already in get a 10% head start, so
// two about as loud do not trade the slot every pass and cut each other's reverb in and out, and one
// that just won a slot keeps it for refl_slot_hold_ms: the player's own footsteps, always nearest,
// took the slots of the sources around them on every step. Every slot renders the configured type:
// handing some a cheaper parametric reverb meant swapping types as the ranking moved, and the two
// differ in level and colour. A source's reflection source and effect are made when it first wins a
// slot, a few per tick, and are kept a while after (see release_idle_reflections).
int SteamAudioServer::set_reflection_inputs() {
	constexpr uint64_t refl_slot_hold_ms = 1500;
	constexpr uint64_t refl_swap_fade_ms = 300;
	constexpr int max_creations_per_tick = 2;
	const uint64_t now = Time::get_singleton()->get_ticks_msec();
	refl_candidates.clear();
	for (auto ls : local_states) {
		if (ls->sim_audible && ls->cfg.is_reflection_on && ls->sim_distance <= ls->cfg.max_refl_dist) {
			// Of two as loud, the one that reaches the listener by itself matters more: the reverb of one
			// shut away behind walls mostly stays there with it.
			float reach = ls->cfg.is_occlusion_on ? ls->direct_outputs.occlusion : 1.0f;
			if (ls->path_active.load() && !ls->path_sh.empty() && ls->loudness > 0.0f) {
				reach = std::max(reach, ls->path_sh[0] / 0.28209479f * ls->volume_linear / ls->loudness);
			}
			float rank = -ls->loudness * (0.25f + 0.75f * std::clamp(reach, 0.0f, 1.0f));
			if (ls->refl_in_sim) {
				rank = now - ls->refl_slot_since < refl_slot_hold_ms ? -1e30f : rank * 1.1f;
			}
			refl_candidates.emplace_back(rank, ls);
		} else {
			clear_reflection_inputs(ls);
		}
	}
	stat_refl_candidates.store(int(refl_candidates.size()));
	std::sort(refl_candidates.begin(), refl_candidates.end(),
			[](const auto &a, const auto &b) { return a.first < b.first; });
	const size_t room = size_t(std::max(SteamAudioConfig::max_num_refl_srcs, 0));
	for (size_t i = room; i < refl_candidates.size(); i++) {
		clear_reflection_inputs(refl_candidates[i].second);
		refl_candidates[i].second->refl_in_range.store(false);
	}
	if (refl_candidates.size() > room) {
		refl_candidates.resize(room);
	}

	const IPLReflectionEffectType global_type = SteamAudioConfig::reflection_type;
	int creations = 0;
	bool changed = false;
	int simulated = 0;
	for (auto &candidate : refl_candidates) {
		LocalSteamAudioState *ls = candidate.second;
		const IPLReflectionEffectType wanted = effective_reflection_type(ls->cfg, global_type);
		if (ls->src.refl_src == nullptr) {
			if (creations >= max_creations_per_tick) {
				clear_reflection_inputs(ls);
				continue;
			}
			creations++;
			if (!create_reflection_resources(ls, wanted, changed)) {
				continue;
			}
		} else if (ls->refl_fx_type != wanted) {
			// Only when the player's own setting changes. The old effect fades out first:
			// harvest_reflections reports no slot while this is set.
			if (ls->refl_swap_at == 0) {
				ls->refl_swap_at = now + refl_swap_fade_ms;
				ls->refl_in_range.store(false);
			} else if (now >= ls->refl_swap_at && creations < max_creations_per_tick) {
				creations++;
				swap_reflection_effect(ls, wanted);
				ls->refl_swap_at = 0;
			}
		} else {
			ls->refl_swap_at = 0;
		}
		IPLSimulationInputs inputs = reflection_inputs(ls);
		ls->refl_input_epoch = ls->ear_epoch;
		if (ls->source_ear_valid) {
			inputs.source.origin = ls->source_ear;
		}
		if (ls->cfg.is_baked_reverb_on && get_pathing_probes() != nullptr) {
			inputs.baked = IPL_TRUE;
			inputs.bakedDataIdentifier.type = IPL_BAKEDDATATYPE_REFLECTIONS;
			inputs.bakedDataIdentifier.variation = IPL_BAKEDDATAVARIATION_REVERB;
		}
		iplSourceSetInputs(ls->src.refl_src, IPL_SIMULATIONFLAGS_REFLECTIONS, &inputs);
		if (!ls->refl_in_sim) {
			ls->refl_slot_since = now;
		}
		ls->refl_in_sim = true;
		ls->refl_last_held = now;
		ls->refl_input_pos = ls->sim_coords.origin;
		simulated++;
	}

	changed = release_idle_reflections(now) || changed;
	if (changed) {
		iplSimulatorCommit(global_state.sim);
	}
	return simulated;
}

// A source out of the simulation keeps its reflection source and effect, and with them its last
// reverb, for refl_keep_ms, but no more of them than refl_keep_spare beyond max_reflection_sources:
// each carries several MB of energy fields and impulse responses. The longest unused go first.
bool SteamAudioServer::release_idle_reflections(uint64_t now) {
	constexpr uint64_t refl_keep_ms = 60000;
	constexpr int refl_keep_spare = 16;
	idle_reflections.clear();
	for (auto ls : local_states) {
		if (ls->src.refl_src != nullptr && !ls->refl_in_sim) {
			idle_reflections.push_back(ls);
		}
	}
	std::sort(idle_reflections.begin(), idle_reflections.end(),
			[](const LocalSteamAudioState *a, const LocalSteamAudioState *b) { return a->refl_last_held < b->refl_last_held; });
	const int kept = stat_refl_resources.load();
	const int over = kept - (std::max(SteamAudioConfig::max_num_refl_srcs, 0) + refl_keep_spare);
	bool released = false;
	for (size_t i = 0; i < idle_reflections.size(); i++) {
		LocalSteamAudioState *ls = idle_reflections[i];
		if (int(i) < over || now - ls->refl_last_held > refl_keep_ms) {
			release_reflection_resources(ls);
			released = true;
		}
	}
	return released;
}

// Game thread, worker idle; the caller commits the simulator.
bool SteamAudioServer::create_reflection_resources(LocalSteamAudioState *ls, IPLReflectionEffectType type, bool &added) {
	IPLSource source = take_source(global_state.sim, spare_refl_sources, added);
	if (source == nullptr) {
		return false;
	}
	ls->src.refl_src = source;
	ls->refl_last_held = Time::get_singleton()->get_ticks_msec();
	swap_reflection_effect(ls, type);
	stat_refl_resources.fetch_add(1);
	return true;
}

// Game thread. The new effect is made before the lock and the old one released after it, so the
// audio thread waits for neither.
void SteamAudioServer::swap_reflection_effect(LocalSteamAudioState *ls, IPLReflectionEffectType type) {
	IPLReflectionEffect effect = make_reflection_effect(type);
	IPLReflectionEffect old = nullptr;
	IPLReflectionEffectType old_type;
	{
		std::lock_guard<std::mutex> lock(global_state.refl_ir_lock);
		old = ls->fx.refl;
		old_type = ls->refl_fx_type;
		ls->fx.refl = effect;
		ls->refl_fx_type = type;
	}
	if (old != nullptr && old_type != IPL_REFLECTIONEFFECTTYPE_PARAMETRIC) {
		stat_conv_effects.fetch_sub(1);
	}
	if (effect != nullptr && type != IPL_REFLECTIONEFFECTTYPE_PARAMETRIC) {
		stat_conv_effects.fetch_add(1);
	}
	recycle_effect(old, old_type);
}

// Game thread. The mix is off the effect and the impulse response once this returns.
void SteamAudioServer::take_reflection_effect(LocalSteamAudioState *ls) {
	IPLReflectionEffect old = nullptr;
	IPLReflectionEffectType old_type;
	{
		std::lock_guard<std::mutex> lock(global_state.refl_ir_lock);
		old = ls->fx.refl;
		old_type = ls->refl_fx_type;
		ls->fx.refl = nullptr;
		// Its impulse response lives in the source about to be released.
		ls->refl_outputs = IPLReflectionEffectParams{};
		ls->refl_in_range.store(false);
	}
	if (old != nullptr && old_type != IPL_REFLECTIONEFFECTTYPE_PARAMETRIC) {
		stat_conv_effects.fetch_sub(1);
	}
	recycle_effect(old, old_type);
}

// Game thread, worker idle; the caller commits the simulator.
void SteamAudioServer::release_reflection_resources(LocalSteamAudioState *ls) {
	take_reflection_effect(ls);
	if (ls->src.leak_src != nullptr) {
		release_leak_resources(ls);
		iplSimulatorCommit(global_state.leak_sim);
	}
	clear_reflection_inputs(ls);
	if (ls->src.refl_src != nullptr) {
		recycle_source(global_state.sim, spare_refl_sources, ls->src.refl_src);
		stat_refl_resources.fetch_sub(1);
	}
	ls->refl_swap_at = 0;
}

GlobalSteamAudioState *SteamAudioServer::get_global_state(bool should_init) {
	self->init_mux.lock();
	if (self->is_global_state_init.load()) {
		self->init_mux.unlock();
		return &self->global_state;
	}

	if (!should_init || self->init_failed) {
		self->init_mux.unlock();
		return nullptr;
	}

	SteamAudio::log(SteamAudio::log_info, "Initializing SteamAudioServer global state");

	global_state.audio_cfg = create_audio_cfg();
	global_state.ctx = create_ctx();

	IPLSceneSettings scene_cfg = create_scene_cfg(global_state.ctx);
	IPLerror err = iplSceneCreate(global_state.ctx, &scene_cfg, &global_state.scene);
	handleErr(err);
	for (auto m : static_meshes_to_add) {
		iplStaticMeshAdd(m, global_state.scene);
		num_static_meshes++;
	}

	global_state.sim = create_simulator(global_state.ctx, global_state.audio_cfg, scene_cfg,
			static_cast<IPLSimulationFlags>(IPL_SIMULATIONFLAGS_DIRECT | IPL_SIMULATIONFLAGS_REFLECTIONS | IPL_SIMULATIONFLAGS_PATHING));
	global_state.direct_sim = create_simulator(global_state.ctx, global_state.audio_cfg, scene_cfg, IPL_SIMULATIONFLAGS_DIRECT);
	global_state.hrtf = create_hrtf(global_state.ctx, global_state.audio_cfg);
	global_state.ambi_enc_effect = create_ambisonics_encode_effect(
			global_state.ctx, global_state.audio_cfg);
	global_state.ambi_dec_effect = create_ambisonics_decode_effect(
			global_state.ctx, global_state.audio_cfg, global_state.hrtf);

	// Any of these can fail on a machine Steam Audio does not support, and every later call
	// would then be made on a null handle. Give up cleanly instead, once.
	if (global_state.ctx == nullptr || global_state.scene == nullptr || global_state.sim == nullptr || global_state.direct_sim == nullptr ||
			global_state.hrtf == nullptr || global_state.ambi_enc_effect == nullptr ||
			global_state.ambi_dec_effect == nullptr) {
		init_failed = true;
		release_global_state();
		num_static_meshes = 0;
		init_mux.unlock();
		UtilityFunctions::push_error(
				"[godot-steam-audio] Steam Audio could not be initialized, so spatial audio is off for this "
				"session. Sources still play through Godot's own 3D audio.");
		return nullptr;
	}

	global_state.reverb_eq = make_reverb_eq(global_state.ctx, global_state.audio_cfg, global_state.hrtf, global_state.ambi_dec_effect, SteamAudioConfig::max_ambisonics_order);

	iplSimulatorSetScene(global_state.sim, global_state.scene);
	iplSimulatorCommit(global_state.sim);
	iplSimulatorSetScene(global_state.direct_sim, global_state.scene);
	iplSimulatorCommit(global_state.direct_sim);
	create_gap_probe(scene_cfg);
	// Optional: without them reverb just does not pass partitions.
	global_state.scout_sim = create_simulator(global_state.ctx, global_state.audio_cfg, scene_cfg, IPL_SIMULATIONFLAGS_DIRECT);
	global_state.leak_sim = create_simulator(global_state.ctx, global_state.audio_cfg, scene_cfg, IPL_SIMULATIONFLAGS_REFLECTIONS);
	if (global_state.scout_sim != nullptr && global_state.leak_sim != nullptr) {
		iplSimulatorSetScene(global_state.scout_sim, global_state.scene);
		iplSimulatorCommit(global_state.scout_sim);
		iplSimulatorSetScene(global_state.leak_sim, global_state.scene);
		iplSimulatorCommit(global_state.leak_sim);
		create_scout();
	} else {
		iplSimulatorRelease(&global_state.scout_sim);
		iplSimulatorRelease(&global_state.leak_sim);
	}

	is_global_state_init.store(true);
	init_mux.unlock();

	SteamAudio::log(SteamAudio::log_info, "Initialized SteamAudioServer global state");
	start_refl_sim();
	return &global_state;
}

void SteamAudioServer::start_refl_sim() {
	refl_thread.instantiate();
	refl_thread->start(callable_mp(this, &SteamAudioServer::run_refl_sim));
}

void SteamAudioServer::run_refl_sim() {
	while (is_running.load()) {
		bool run_reflections = false;
		bool run_pathing = false;
		bool run_leak = false;
		{
			std::unique_lock<std::mutex> lock(this->refl_mux);
			cv.wait(lock, [&] { return is_refl_thread_processing.load() || !is_running.load(); });
			run_reflections = worker_runs_reflections;
			run_pathing = worker_runs_pathing;
			run_leak = worker_runs_leak;
		}
		// Woken to shut down: the scene and simulator are about to go.
		if (!is_running.load()) {
			break;
		}
		commit_moved_geometry();
		if (run_reflections) {
			SteamAudio::log(SteamAudio::log_debug, "running reflection sim");
			ScopedTimer refl_timer(stat_refl_ms);
			iplSimulatorRunReflections(global_state.sim);
		}
		if (run_reflections) {
			stat_refl_passes.fetch_add(1);
		}
		if (run_leak) {
			ScopedTimer leak_timer(stat_leak_ms);
			iplSimulatorRunReflections(global_state.leak_sim);
		}
		if (run_pathing) {
			ScopedTimer pathing_timer(stat_pathing_ms);
			path_trace.clear();
			iplSimulatorRunPathing(global_state.sim);
			measure_detours();
			pathing_passes.fetch_add(1);
		}
		refill_spares();
		mark_refl_idle();
	}
}

void SteamAudioServer::mark_refl_idle() {
	{
		// Taken so a waiter cannot miss the notification between the store and the wait.
		std::lock_guard<std::mutex> lock(refl_mux);
		is_refl_thread_processing.store(false);
	}
	refl_done_cv.notify_all();
}

void SteamAudioServer::wait_for_refl_idle() {
	if (!is_refl_thread_processing.load()) {
		return;
	}
	std::unique_lock<std::mutex> lock(refl_mux);
	refl_done_cv.wait(lock, [&] {
		return !is_refl_thread_processing.load() || !is_running.load();
	});
}

// Applies everything that changes the scene or the simulator, then commits once. Steam Audio
// asks for exactly this: "For best performance, call this function once after all changes have
// been made for a given frame." Only called from tick(), with the reflection thread parked.
void SteamAudioServer::flush_scene_changes() {
	std::vector<std::pair<const void *, std::function<void()>>> geometry;
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		geometry.swap(pending_geometry);
	}
	for (auto &pending : geometry) {
		pending.second();
	}
	// Geometry that only moved is left to the worker (commit_moved_geometry); it is applied
	// here just when meshes came or went and the scene is rebuilt anyway.
	if (scene_needs_commit.exchange(false)) {
		std::vector<std::pair<IPLInstancedMesh, IPLMatrix4x4>> transforms;
		std::vector<MeshChange> changes;
		std::vector<IPLStaticMesh> dropped_static;
		std::vector<IPLInstancedMesh> dropped_instanced;
		{
			std::lock_guard<std::mutex> lock(scene_mux);
			transforms.swap(pending_dynamic_transforms);
			changes.swap(pending_mesh_changes);
			dropped_static.swap(dropped_static_meshes);
			dropped_instanced.swap(dropped_instanced_meshes);
		}
		for (const MeshChange &change : changes) {
			apply_mesh_change(change);
		}
		if (!changes.empty()) {
			gap_known.clear();
		}
		for (auto &pending : transforms) {
			iplInstancedMeshUpdateTransform(pending.first, global_state.scene, pending.second);
			place_gap_shape(pending.first, pending.second);
		}
		ScopedTimer commit_timer(stat_commit_ms);
		iplSceneCommit(global_state.scene);
		for (auto &mesh : dropped_static) {
			iplStaticMeshRelease(&mesh);
		}
		for (auto &mesh : dropped_instanced) {
			iplInstancedMeshRelease(&mesh);
		}
	}
	std::vector<IPLSource> sources;
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		sources.swap(pending_sources_to_add);
	}
	for (auto source : sources) {
		iplSourceAdd(source, global_state.sim);
	}
	// Sources added or removed after startup only take part in simulations once committed.
	if (!sources.empty() || sim_needs_commit.exchange(false)) {
		iplSimulatorCommit(global_state.sim);
	}
}

// Start of a worker pass. Embree rebuilds its whole acceleration structure on a commit, about
// 10 ms for a level: on the game thread that was a dropped frame every pass while a door moved.
void SteamAudioServer::commit_moved_geometry() {
	std::vector<std::pair<IPLInstancedMesh, IPLMatrix4x4>> transforms;
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		transforms.swap(pending_dynamic_transforms);
	}
	if (transforms.empty()) {
		return;
	}
	std::lock_guard<std::mutex> trace(scene_trace_mux);
	ScopedTimer commit_timer(stat_commit_ms);
	for (auto &pending : transforms) {
		iplInstancedMeshUpdateTransform(pending.first, global_state.scene, pending.second);
		place_gap_shape(pending.first, pending.second);
	}
	iplSceneCommit(global_state.scene);
}

// A source that keeps pathing inputs after its probe batch is gone sends the simulator looking
// for a path simulator that no longer exists.
static void clear_pathing_inputs(LocalSteamAudioState *ls) {
	if (!ls->path_in_sim) {
		return;
	}
	IPLSimulationInputs inputs{};
	iplSourceSetInputs(ls->src.src, IPL_SIMULATIONFLAGS_PATHING, &inputs);
	ls->path_in_sim = false;
	ls->path_active.store(false);
	ls->path_last.clear();
}

// Probe batches enter the simulator here, inside tick()'s window, because both the bake and
// iplSimulatorAddProbeBatch touch state the reflection thread is otherwise using.
void SteamAudioServer::flush_probe_batches() {
	std::vector<SteamAudioProbeBatch *> pending;
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		pending.swap(pending_probe_batches);
	}
	if (pending.empty()) {
		return;
	}
	for (SteamAudioProbeBatch *pb : pending) {
		if (!pb->build() || pb->get_batch() == nullptr) {
			continue;
		}
		iplSimulatorAddProbeBatch(global_state.sim, pb->get_batch());
		pb->mark_registered(true);
		probe_batches.push_back(pb);
	}
	iplSimulatorCommit(global_state.sim);
}

void SteamAudioServer::add_probe_batch(SteamAudioProbeBatch *batch) {
	std::lock_guard<std::mutex> lock(scene_mux);
	pending_probe_batches.push_back(batch);
}

void SteamAudioServer::remove_probe_batch(SteamAudioProbeBatch *batch) {
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		auto pending = std::find(pending_probe_batches.begin(), pending_probe_batches.end(), batch);
		if (pending != pending_probe_batches.end()) {
			pending_probe_batches.erase(pending);
		}
	}
	auto found = std::find(probe_batches.begin(), probe_batches.end(), batch);
	if (found == probe_batches.end()) {
		return;
	}
	probe_batches.erase(found);
	if (!is_global_state_init.load()) {
		return;
	}
	wait_for_refl_idle();
	for (auto ls : local_states) {
		clear_pathing_inputs(ls);
	}
	iplSimulatorRemoveProbeBatch(global_state.sim, batch->get_batch());
	batch->mark_registered(false);
	sim_needs_commit.store(true);
}

void SteamAudioServer::set_dynamic_geometry_present(bool present) {
	// Idempotent on purpose: the callers are a bake's entry and its several exits, and adding a
	// mesh Steam Audio already has, or removing one it does not, corrupts the scene.
	if (present == !dynamic_geometry_hidden) {
		return;
	}
	dynamic_geometry_hidden = !present;
	for (IPLInstancedMesh mesh : dynamic_meshes) {
		if (present) {
			iplInstancedMeshAdd(mesh, global_state.scene);
		} else {
			iplInstancedMeshRemove(mesh, global_state.scene);
		}
	}
	iplSceneCommit(global_state.scene);
}

bool SteamAudioServer::rebuild_probe_batch(SteamAudioProbeBatch *batch, const String &path) {
	if (!self->is_global_state_init.load()) {
		return batch->rebuild(path);
	}
	std::lock_guard<std::mutex> tick_lock(self->tick_mux);
	self->wait_for_refl_idle();
	self->flush_scene_changes();

	bool was_registered = std::find(self->probe_batches.begin(), self->probe_batches.end(), batch) != self->probe_batches.end();
	if (was_registered && batch->get_batch() != nullptr) {
		for (auto ls : self->local_states) {
			clear_pathing_inputs(ls);
		}
		iplSimulatorRemoveProbeBatch(self->global_state.sim, batch->get_batch());
	}
	{
		// It may still be queued from entering the tree this frame. This build supersedes that
		// one, so drop it from the queue rather than building the same batch twice.
		std::lock_guard<std::mutex> lock(self->scene_mux);
		auto pending = std::find(self->pending_probe_batches.begin(), self->pending_probe_batches.end(), batch);
		if (pending != self->pending_probe_batches.end()) {
			self->pending_probe_batches.erase(pending);
		}
	}
	bool ok = batch->rebuild(path);
	// Registering here as well as on ready. With prepare_on_ready off the batch was never
	// registered, so baking it produced real probes, a real file and a real probe count that
	// the simulator could not see: identical in effect to having no probes at all.
	if (was_registered || batch->is_inside_tree()) {
		if (ok && batch->get_batch() != nullptr) {
			if (!was_registered) {
				self->probe_batches.push_back(batch);
			}
			iplSimulatorAddProbeBatch(self->global_state.sim, batch->get_batch());
			batch->mark_registered(true);
		} else if (was_registered) {
			self->probe_batches.erase(std::find(self->probe_batches.begin(), self->probe_batches.end(), batch));
			batch->mark_registered(false);
		}
		iplSimulatorCommit(self->global_state.sim);
	}
	return ok;
}

IPLProbeBatch SteamAudioServer::get_pathing_probes() const {
	if (probe_batches.empty()) {
		return nullptr;
	}
	return probe_batches.front()->get_batch();
}

// In plain view the route is the straight line, as Steam Audio itself returns it for a source it
// simulates. One without a slot is given it here, so that behind the next corner it carries on from
// there until its first real route is found, instead of falling silent for a pass.
static void route_in_view(LocalSteamAudioState *ls, const IPLVector3 &listener) {
	const IPLVector3 &at = ls->sim_coords.origin;
	const float dx = at.x - listener.x, dy = at.y - listener.y, dz = at.z - listener.z;
	const float length = std::max(std::sqrt(dx * dx + dy * dy + dz * dz), 1e-4f);
	const float level = ls->cfg.is_dist_attn_on ? ls->direct_outputs.distanceAttenuation : 1.0f;
	const float sh[4] = { 0.28209479f * level, -0.48860251f * level * dx / length, 0.48860251f * level * dy / length, -0.48860251f * level * dz / length };
	std::lock_guard<std::mutex> lock(ls->path_mux);
	for (int i = 0; i < int(ls->path_sh.size()); i++) {
		ls->path_sh[i] = i < 4 ? sh[i] : 0.0f;
	}
	for (int i = 0; i < IPL_NUM_BANDS; i++) {
		ls->path_outputs.eqCoeffs[i] = 1.0f;
	}
	ls->path_active.store(!ls->path_sh.empty());
}

// Worker idle. Pathing traces against the scene (path validation, and the real-time search for
// another route when a baked one is blocked), which with stale probes took 20 ms and more per
// call, so it runs on the worker after the reflections rather than on the game thread. Each search
// costs a few milliseconds, so only max_pathing_sources get one: the loudest, weighted by how much
// of them is hidden, since a path only stands in for the hidden part. Sources in plain view keep a
// small weight, so their route is ready when they go behind something. Like a reflection slot, one
// just won is kept for a moment.
// Steam Audio looks for a way around a blocked route by flooding the whole probe graph, for every
// source behind a shut door and in every pass: milliseconds each, growing with the level. Baked
// routes are checked in every pass for next to nothing, and those sources take turns at the search,
// on an account that fills by a fixed time per pass and may be overdrawn by the last one.
constexpr float kSearchMsPerPass = 12.0f;
constexpr uint64_t kPathHoldMs = 250;

void SteamAudioServer::pick_path_searchers(size_t room) {
	path_searchers.clear();
	for (size_t i = 0; i < std::min(room, path_candidates.size()); i++) {
		LocalSteamAudioState *ls = path_candidates[i].second;
		if (ls->path_blocked && ls->cfg.path_validation) {
			path_searchers.push_back(ls);
		}
	}
	if (path_searchers.empty()) {
		return;
	}
	// The longest wait first; one that has a way around needs it kept up to date more than one without.
	const auto wait = [this](const LocalSteamAudioState *ls) {
		return ls->path_searched == 0 ? UINT32_MAX : (harvested_passes - ls->path_searched) * (ls->path_active.load() ? 4u : 1u);
	};
	std::stable_sort(path_searchers.begin(), path_searchers.end(),
			[&wait](const auto *a, const auto *b) { return wait(a) > wait(b); });
	const bool fresh = path_searchers.front()->path_searched == 0;
	const size_t allowed = search_account_ms > 0.0f ? size_t(std::max(1.0f, search_account_ms / std::max(search_cost_ms, 0.01f))) : size_t(fresh);
	path_searchers.resize(std::min(path_searchers.size(), allowed));
}

int SteamAudioServer::set_pathing_inputs() {
	constexpr uint64_t path_slot_hold_ms = 1500;
	const uint64_t now = Time::get_singleton()->get_ticks_msec();
	IPLProbeBatch probes = get_pathing_probes();
	path_candidates.clear();
	for (auto ls : local_states) {
		if (probes == nullptr || !ls->sim_audible || !ls->cfg.is_pathing_on || ls->src.src == nullptr) {
			clear_pathing_inputs(ls);
			ls->path_slot = false;
			ls->path_active.store(false);
			continue;
		}
		const float hidden = ls->cfg.is_occlusion_on ? 1.0f - ls->direct_outputs.occlusion : 1.0f;
		float score = ls->loudness * (hidden + 0.05f);
		if (ls->path_slot) {
			score = now - ls->path_slot_since < path_slot_hold_ms ? 1e30f : score * 1.1f;
		}
		path_candidates.emplace_back(score, ls);
	}
	std::sort(path_candidates.begin(), path_candidates.end(),
			[](const auto &a, const auto &b) { return a.first > b.first; });
	const size_t room = size_t(std::max(SteamAudioConfig::max_num_path_srcs, 0));
	pick_path_searchers(room);
	int num_path_srcs = 0;
	path_jobs.clear();
	path_jobs.reserve(path_candidates.size());
	for (size_t i = 0; i < path_candidates.size(); i++) {
		LocalSteamAudioState *ls = path_candidates[i].second;
		ls->path_job = -1;
		const bool in_view = ls->cfg.is_occlusion_on && ls->direct_outputs.occlusion >= 0.5f;
		if (i >= room) {
			clear_pathing_inputs(ls);
			ls->path_slot = false;
			if (in_view) {
				route_in_view(ls, global_state.listener_coords.origin);
			} else {
				ls->path_active.store(false);
			}
			continue;
		}
		if (!ls->path_slot) {
			if (in_view) {
				route_in_view(ls, global_state.listener_coords.origin);
			}
			ls->path_slot = true;
			ls->path_slot_since = now;
		}
		IPLSimulationInputs inputs{};
		inputs.flags = IPL_SIMULATIONFLAGS_PATHING;
		inputs.source = ls->sim_coords;
		ls->path_job = int(path_jobs.size());
		const bool search = std::find(path_searchers.begin(), path_searchers.end(), ls) != path_searchers.end();
		path_jobs.push_back(PathJob{ ls->src.src, ls->sim_coords.origin, ls->cfg.min_attn_dist, search });
		inputs.distanceAttenuationModel.type = IPL_DISTANCEATTENUATIONTYPE_CALLBACK;
		inputs.distanceAttenuationModel.callback = on_path_distance;
		inputs.distanceAttenuationModel.userData = &path_jobs.back();
		inputs.pathingProbes = probes;
		inputs.visRadius = ls->cfg.path_vis_radius;
		inputs.visThreshold = ls->cfg.path_vis_threshold;
		inputs.visRange = ls->cfg.path_vis_range;
		inputs.pathingOrder = ls->cfg.pathing_order;
		// Steam Audio 4.8 checks a baked path against the current scene, and then uses it anyway
		// unless findAlternatePaths sends it back to the path finder; on_path_distance silences it.
		inputs.enableValidation = ls->cfg.path_validation ? IPL_TRUE : IPL_FALSE;
		inputs.findAlternatePaths = search ? IPL_TRUE : IPL_FALSE;
		iplSourceSetInputs(ls->src.src, IPL_SIMULATIONFLAGS_PATHING, &inputs);
		ls->path_in_sim = true;
		num_path_srcs++;
	}
	return num_path_srcs;
}

// Worker idle: copies what its last pass found for each source it simulated.
void SteamAudioServer::harvest_pathing() {
	const uint32_t passes = pathing_passes.load();
	if (passes == harvested_passes) {
		return; // No pass ran since the last look (one skipped while sources changed).
	}
	harvested_passes = passes;
	const uint64_t now = Time::get_singleton()->get_ticks_msec();
	const float spent = stat_pathing_ms.load();
	search_account_ms = std::min(search_account_ms + kSearchMsPerPass - spent, 2.0f * kSearchMsPerPass);
	if (const int searches = stat_path_searches.load(); searches > 0) {
		search_cost_ms = std::max(spent / float(searches), search_cost_ms * 0.95f);
	}
	for (auto ls : local_states) {
		if (!ls->path_in_sim) {
			continue;
		}
		IPLSimulationOutputs outputs{};
		iplSourceGetOutputs(ls->src.src, IPL_SIMULATIONFLAGS_PATHING, &outputs);
		const int channels = std::min(ambisonic_channels_from(ls->cfg.pathing_order), int(ls->path_sh.size()));
		bool kept = outputs.pathing.shCoeffs != nullptr && int(ls->path_last.size()) == channels;
		for (int i = 0; kept && i < channels; i++) {
			kept = std::memcmp(&outputs.pathing.shCoeffs[i], &ls->path_last[i], sizeof(float)) == 0;
		}
		ls->path_last.assign(channels, 0.0f);
		for (int i = 0; outputs.pathing.shCoeffs != nullptr && i < channels; i++) {
			ls->path_last[i] = outputs.pathing.shCoeffs[i];
		}
		float open = 1.0f;
		if (ls->path_job >= 0 && ls->path_job < int(path_jobs.size())) {
			const PathJob &job = path_jobs[size_t(ls->path_job)];
			if (job.search) {
				ls->path_searched = passes;
			} else {
				if (!ls->path_blocked) {
					ls->path_searched = 0;
					ls->path_blocked_since = now;
				}
				ls->path_blocked = job.blocked;
				// What was last found holds until its turn; a route just shut, only for a moment.
				if (job.blocked && (ls->path_searched != 0 || now - ls->path_blocked_since < kPathHoldMs)) {
					continue;
				}
			}
			open = job.detour_gain;
		}
		std::lock_guard<std::mutex> lock(ls->path_mux);
		for (int i = 0; i < IPL_NUM_BANDS; i++) {
			ls->path_outputs.eqCoeffs[i] = outputs.pathing.eqCoeffs[i];
		}
		float energy = 0.0f;
		for (int i = 0; i < int(ls->path_sh.size()); i++) {
			float coefficient = !kept && i < channels ? ls->path_last[i] * open : 0.0f;
			ls->path_sh[i] = coefficient;
			energy += coefficient * coefficient;
		}
		// All-zero coefficients are how Steam Audio says no route reaches the listener.
		ls->path_active.store(energy > 0.0f);
	}
}

void SteamAudioServer::add_listener(SteamAudioListener *lis) {
	std::lock_guard<std::mutex> lock(self->tick_mux);
	self->listener = lis;
}

void SteamAudioServer::add_local_state(LocalSteamAudioState *ls) {
	std::lock_guard<std::mutex> lock(self->tick_mux);
	if (std::find(self->local_states.begin(), self->local_states.end(), ls) == self->local_states.end()) {
		self->local_states.push_back(ls);
	}
}

void SteamAudioServer::remove_local_state(LocalSteamAudioState *ls) {
	std::lock_guard<std::mutex> lock(tick_mux);
	auto it = std::find(local_states.begin(), local_states.end(), ls);
	if (it == local_states.end()) {
		return;
	}
	local_states.erase(it);
}

// Meshes come and go in the scene between two passes, in the order they were asked for: waiting for
// the ray tracer here stood the game still for up to a whole pass.
void SteamAudioServer::add_static_mesh(IPLStaticMesh mesh) {
	if (!is_global_state_init.load()) {
		static_meshes_to_add.push_back(mesh);
		return;
	}
	num_static_meshes++;
	queue_mesh_change(MeshChange{ mesh, nullptr, true });
}

bool SteamAudioServer::queue_geometry(const void *owner, std::function<void()> create) {
	if (!is_global_state_init.load() || !is_refl_thread_processing.load()) {
		return false;
	}
	std::lock_guard<std::mutex> lock(scene_mux);
	pending_geometry.emplace_back(owner, std::move(create));
	return true;
}

void SteamAudioServer::forget_geometry(const void *owner) {
	std::lock_guard<std::mutex> lock(scene_mux);
	pending_geometry.erase(std::remove_if(pending_geometry.begin(), pending_geometry.end(),
								   [owner](const auto &pending) { return pending.first == owner; }),
			pending_geometry.end());
}

void SteamAudioServer::queue_mesh_change(const MeshChange &change) {
	std::lock_guard<std::mutex> lock(scene_mux);
	pending_mesh_changes.push_back(change);
	scene_needs_commit.store(true);
}

GeometryPrint SteamAudioServer::get_level_print() const {
	GeometryPrint level;
	for (const GeometryPrint *print : geometry_prints) {
		if (print->empty) {
			continue;
		}
		level.bounds = level.empty ? print->bounds : level.bounds.merge(print->bounds);
		level.empty = false;
		level.hash += print->hash;
	}
	return level;
}

void SteamAudioServer::remove_static_mesh(IPLStaticMesh mesh) {
	if (!is_global_state_init.load()) {
		auto it = std::find(static_meshes_to_add.begin(), static_meshes_to_add.end(), mesh);
		if (it != static_meshes_to_add.end()) {
			static_meshes_to_add.erase(it);
		}
		return;
	}
	num_static_meshes--;
	queue_mesh_change(MeshChange{ mesh, nullptr, false });
}

void SteamAudioServer::add_dynamic_mesh(IPLInstancedMesh mesh, const std::vector<IPLVector3> &corners, const IPLMatrix4x4 &to_world) {
	if (!is_global_state_init.load()) {
		SteamAudio::log(SteamAudio::log_error, "Adding a dynamic mesh, but SteamAudio is not initialized.");
		return;
	}
	queue_mesh_change(MeshChange{ nullptr, mesh, true, corners, to_world });
}

void SteamAudioServer::remove_dynamic_mesh(IPLInstancedMesh mesh) {
	if (!is_global_state_init.load()) {
		return; // We've probably already deleted the scene.
	}
	// Drop any transform update still queued for a mesh that is going away.
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		pending_dynamic_transforms.erase(
				std::remove_if(pending_dynamic_transforms.begin(), pending_dynamic_transforms.end(),
						[mesh](const std::pair<IPLInstancedMesh, IPLMatrix4x4> &pending) {
							return pending.first == mesh;
						}),
				pending_dynamic_transforms.end());
	}
	queue_mesh_change(MeshChange{ nullptr, mesh, false });
}

void SteamAudioServer::apply_mesh_change(const MeshChange &change) {
	if (change.fixed != nullptr) {
		if (change.added) {
			iplStaticMeshAdd(change.fixed, global_state.scene);
		} else {
			iplStaticMeshRemove(change.fixed, global_state.scene);
		}
		return;
	}
	auto found = std::find(dynamic_meshes.begin(), dynamic_meshes.end(), change.moving);
	gap_shapes.erase(std::remove_if(gap_shapes.begin(), gap_shapes.end(),
							 [&change](const GapShape &shape) { return shape.mesh == change.moving; }),
			gap_shapes.end());
	if (change.added) {
		gap_shapes.push_back(GapShape{ change.moving, change.corners });
		gap_shapes.back().place(change.to_world);
		dynamic_meshes.push_back(change.moving);
	} else if (found != dynamic_meshes.end()) {
		dynamic_meshes.erase(found);
	}
	// A bake is in progress; its end puts back what is on the list.
	if (dynamic_geometry_hidden) {
		return;
	}
	if (change.added) {
		iplInstancedMeshAdd(change.moving, global_state.scene);
	} else {
		iplInstancedMeshRemove(change.moving, global_state.scene);
	}
}

// Queued rather than applied: dynamic geometry moves every physics frame, and waiting for the
// ray tracer that often would stall the game thread. tick() applies the latest transform.
void SteamAudioServer::update_dynamic_mesh_transform(IPLInstancedMesh mesh, const IPLMatrix4x4 &transform) {
	if (!is_global_state_init.load()) {
		return;
	}
	std::lock_guard<std::mutex> lock(scene_mux);
	for (auto &pending : pending_dynamic_transforms) {
		if (pending.first == mesh) {
			pending.second = transform;
			return;
		}
	}
	pending_dynamic_transforms.emplace_back(mesh, transform);
}

// Start of every tick: the direct simulator is only ever run there, so it can change at any time.
void SteamAudioServer::flush_direct_sources() {
	std::vector<std::pair<IPLSource, LocalSteamAudioState *>> sources;
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		sources.swap(pending_direct_sources);
	}
	if (sources.empty()) {
		return;
	}
	for (auto &pending : sources) {
		iplSourceAdd(pending.first, global_state.direct_sim);
		pending.second->direct_added = true;
	}
	iplSimulatorCommit(global_state.direct_sim);
}

void SteamAudioServer::add_direct_source(IPLSource source, LocalSteamAudioState *ls) {
	if (!is_global_state_init.load()) {
		return;
	}
	std::lock_guard<std::mutex> lock(scene_mux);
	pending_direct_sources.emplace_back(source, ls);
}

// Under tick_mux, so it never overlaps the direct simulation.
void SteamAudioServer::remove_direct_source(IPLSource source) {
	if (!is_global_state_init.load() || source == nullptr) {
		return;
	}
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		auto pending = std::find_if(pending_direct_sources.begin(), pending_direct_sources.end(),
				[source](const auto &p) { return p.first == source; });
		if (pending != pending_direct_sources.end()) {
			pending_direct_sources.erase(pending);
			return;
		}
	}
	iplSourceRemove(source, global_state.direct_sim);
	iplSimulatorCommit(global_state.direct_sim);
}

// Its effects go now, its sources between two passes: the worker may be tracing for them.
void SteamAudioServer::release_source_state(LocalSteamAudioState *ls) {
	std::lock_guard<std::mutex> tick_lock(tick_mux);
	take_leak_effects(ls);
	take_reflection_effect(ls);
	remove_direct_source(ls->src.direct_src);
	iplSourceRelease(&ls->src.direct_src);
	if (is_global_state_init.load()) {
		std::lock_guard<std::mutex> lock(scene_mux);
		// A player can go before tick() has added its source, as a world loaded and freed in quick
		// succession does. That source was never in the simulator, and adding it after its release
		// crashed in iplSourceAdd.
		auto pending = std::find(pending_sources_to_add.begin(), pending_sources_to_add.end(), ls->src.src);
		if (pending != pending_sources_to_add.end()) {
			pending_sources_to_add.erase(pending);
			iplSourceRelease(&ls->src.src);
		}
		stat_refl_resources.fetch_sub(ls->src.refl_src != nullptr ? 1 : 0);
		dropped_sources.push_back({ ls->src.src, global_state.sim });
		dropped_sources.push_back({ ls->src.refl_src, global_state.sim });
		dropped_sources.push_back({ ls->src.leak_src, global_state.leak_sim });
	} else {
		iplSourceRelease(&ls->src.src);
		iplSourceRelease(&ls->src.refl_src);
		iplSourceRelease(&ls->src.leak_src);
	}
	ls->src.direct_src = nullptr;
	ls->src.src = nullptr;
	ls->src.refl_src = nullptr;
	ls->src.leak_src = nullptr;
	ls->direct_added = false;
}

// Worker idle.
void SteamAudioServer::release_dropped_sources() {
	std::vector<DroppedSource> dropped;
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		dropped.swap(dropped_sources);
	}
	bool in_sim = false, in_leak_sim = false;
	for (DroppedSource &d : dropped) {
		if (d.source == nullptr) {
			continue;
		}
		iplSourceRemove(d.source, d.sim);
		in_sim = in_sim || d.sim == global_state.sim;
		in_leak_sim = in_leak_sim || d.sim == global_state.leak_sim;
	}
	// A released source must not still be committed in its simulator.
	if (in_sim) {
		iplSimulatorCommit(global_state.sim);
	}
	if (in_leak_sim) {
		iplSimulatorCommit(global_state.leak_sim);
	}
	for (DroppedSource &d : dropped) {
		iplSourceRelease(&d.source);
	}
}

// Queued rather than applied: this is reached from whichever thread first mixes a player,
// including the audio thread, which must never block waiting for the ray tracer.
void SteamAudioServer::add_source(IPLSource source) {
	if (!is_global_state_init.load()) {
		return;
	}
	std::lock_guard<std::mutex> lock(scene_mux);
	pending_sources_to_add.push_back(source);
}

SteamAudioServer::SteamAudioServer() {
	self = this;
	is_global_state_init.store(false);
	is_refl_thread_processing.store(false);
	is_running.store(true);
	scene_needs_commit.store(false);
	sim_needs_commit.store(false);
}

SteamAudioServer::~SteamAudioServer() {
	is_running.store(false);
	{
		std::unique_lock<std::mutex> lock(refl_mux);
		cv.notify_one();
	}
	if (refl_thread.is_valid()) {
		refl_thread->wait_to_finish();
		refl_thread.unref();
	}

	if (!self->is_global_state_init.load()) {
		return;
	}
	SteamAudio::log(SteamAudio::log_debug, "destroying steam audio server");

	// Cleared before anything is released: nodes are freed in an order this singleton does not
	// control, and a geometry or player destructor that runs afterwards must not call into a
	// released scene or simulator. Every mutator checks this flag first.
	self->is_global_state_init.store(false);
	self->release_global_state();
}

// Releasing a null handle is a no-op in Steam Audio, so this also serves the partial state left
// behind by a failed initialization.
void SteamAudioServer::release_static_mesh(IPLStaticMesh &mesh) {
	if (mesh == nullptr) {
		return;
	}
	if (is_global_state_init.load()) {
		std::lock_guard<std::mutex> lock(scene_mux);
		// Otherwise once it has left the scene (flush_scene_changes).
		(SteamAudioConfig::scene_type == IPL_SCENETYPE_EMBREE ? kept_static_meshes : dropped_static_meshes).push_back(mesh);
		scene_needs_commit.store(true);
		mesh = nullptr;
		return;
	}
	iplStaticMeshRelease(&mesh);
}

void SteamAudioServer::release_instanced_mesh(IPLInstancedMesh &mesh) {
	if (mesh == nullptr) {
		return;
	}
	if (is_global_state_init.load()) {
		std::lock_guard<std::mutex> lock(scene_mux);
		(SteamAudioConfig::scene_type == IPL_SCENETYPE_EMBREE ? kept_instanced_meshes : dropped_instanced_meshes).push_back(mesh);
		scene_needs_commit.store(true);
		mesh = nullptr;
		return;
	}
	iplInstancedMeshRelease(&mesh);
}

void SteamAudioServer::release_global_state() {
	release_dropped_sources();
	// Before the scene, which they hold on to.
	for (auto *meshes : { &kept_static_meshes, &dropped_static_meshes }) {
		for (auto &mesh : *meshes) {
			iplStaticMeshRelease(&mesh);
		}
		meshes->clear();
	}
	for (auto *meshes : { &kept_instanced_meshes, &dropped_instanced_meshes }) {
		for (auto &mesh : *meshes) {
			iplInstancedMeshRelease(&mesh);
		}
		meshes->clear();
	}
	iplAmbisonicsDecodeEffectRelease(&global_state.ambi_dec_effect);
	iplAmbisonicsEncodeEffectRelease(&global_state.ambi_enc_effect);
	iplHRTFRelease(&global_state.hrtf);
	for (auto &source : scout_sources) {
		iplSourceRemove(source, global_state.scout_sim);
		iplSourceRelease(&source);
	}
	scout_sources.clear();
	release_gap_probe();
	release_spares();
	iplSimulatorRelease(&global_state.scout_sim);
	iplSimulatorRelease(&global_state.leak_sim);
	iplSimulatorRelease(&global_state.direct_sim);
	iplSimulatorRelease(&global_state.sim);
	iplSceneRelease(&global_state.scene);
	iplContextRelease(&global_state.ctx);
}

bool SteamAudioServer::save_scene_obj(const String &path) {
	if (!self->is_global_state_init.load()) {
		UtilityFunctions::push_error("[godot-steam-audio] No acoustic scene to export; it only exists while the game is running.");
		return false;
	}
	String out = path.is_empty() ? String("user://steam_audio_scene.obj") : path;
	if (!out.to_lower().ends_with(".obj")) {
		out += ".obj";
	}
	String dir = out.get_base_dir();
	if (!dir.is_empty() && !DirAccess::dir_exists_absolute(dir)) {
		DirAccess::make_dir_recursive_absolute(dir);
	}
	// Steam Audio fprintf()s into whatever fopen returns without checking it, so make sure the
	// path is writable before handing it over.
	Ref<FileAccess> probe = FileAccess::open(out, FileAccess::WRITE);
	if (probe.is_null()) {
		UtilityFunctions::push_error("[godot-steam-audio] Cannot write ", out, ".");
		return false;
	}
	probe->close();

	CharString global = ProjectSettings::get_singleton()->globalize_path(out).utf8();
	std::lock_guard<std::mutex> tick_lock(self->tick_mux);
	self->wait_for_refl_idle();
	self->flush_scene_changes();
	iplSceneSaveOBJ(self->global_state.scene, const_cast<char *>(global.get_data()));
	return true;
}

Dictionary SteamAudioServer::get_stats() const {
	Dictionary stats;
	int direct = 0;
	for (auto ls : local_states) {
		direct += ls->direct_in_sim ? 1 : 0;
	}
	stats["tick_ms"] = stat_tick_ms.load();
	stats["commit_ms"] = stat_commit_ms.load();
	stats["direct_ms"] = stat_direct_ms.load();
	stats["pathing_ms"] = stat_pathing_ms.load();
	stats["gap_ms"] = stat_gap_ms.load();
	stats["path_searches"] = stat_path_searches.load();
	stats["gaps_measured"] = int64_t(stat_gaps_measured.load());
	stats["reflections_ms"] = stat_refl_ms.load();
	stats["reflection_passes"] = stat_refl_passes.load();
	stats["direct_sources"] = direct;
	stats["pathing_sources"] = stat_path_srcs.load();
	stats["reflection_sources"] = stat_refl_srcs.load();
	stats["reflection_candidates"] = stat_refl_candidates.load();
	stats["sources"] = int(local_states.size());
	stats["static_meshes"] = num_static_meshes;
	stats["dynamic_meshes"] = int(dynamic_meshes.size());
	stats["scene_type"] = int(SteamAudioConfig::scene_type);
	stats["slowest_source_init_ms"] = stat_source_init_ms.load();
	stats["mix_ms_total"] = double(stat_mix_ns.load()) / 1e6;
	stats["reflection_resources"] = stat_refl_resources.load();
	stats["convolution_effects"] = stat_conv_effects.load();
	stats["virtual_voices"] = stat_virtual_voices.load();
	stats["leak_ms"] = stat_leak_ms.load();
	stats["leak_sources"] = stat_leak_srcs.load();
	stats["leak_active"] = proxy_active;
	stats["leak_ear"] = Vector3(proxy_pos.x, proxy_pos.y, proxy_pos.z);
	stats["leak_eq"] = Vector3(proxy_eq[0], proxy_eq[1], proxy_eq[2]);
	stats["leak_coverage"] = proxy_coverage;
	return stats;
}

void SteamAudioServer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("tick"), &SteamAudioServer::tick);
	ClassDB::bind_method(D_METHOD("get_stats"), &SteamAudioServer::get_stats);
	ClassDB::bind_method(D_METHOD("save_scene_obj", "path"), &SteamAudioServer::save_scene_obj, DEFVAL("user://steam_audio_scene.obj"));
	ClassDB::bind_static_method("SteamAudioServer", D_METHOD("get_singleton"),
			&SteamAudioServer::get_singleton);
}

SteamAudioServer *SteamAudioServer::get_singleton() {
	return self;
}

SteamAudioServer *SteamAudioServer::self = nullptr;
