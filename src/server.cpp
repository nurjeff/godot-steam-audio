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
#include "player.hpp"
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

// Only while the reflection thread is parked: it reads the inputs.
static void clear_reflection_inputs(LocalSteamAudioState *ls) {
	if (!ls->refl_in_sim) {
		return;
	}
	IPLSimulationInputs inputs{};
	iplSourceSetInputs(ls->src.src, IPL_SIMULATIONFLAGS_REFLECTIONS, &inputs);
	ls->refl_in_sim = false;
}

// No flags: the direct simulator skips its occlusion and transmission rays.
static void clear_direct_inputs(LocalSteamAudioState *ls) {
	if (!ls->direct_in_sim) {
		return;
	}
	IPLSimulationInputs inputs{};
	iplSourceSetInputs(ls->src.src, IPL_SIMULATIONFLAGS_DIRECT, &inputs);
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
		if (player == nullptr || !player->is_inside_tree() || !player->is_playing()) {
			clear_direct_inputs(ls);
			continue;
		}
		const Transform3D transform = player->get_global_transform();
		ls->sim_distance = transform.origin.distance_to(listener_position);
		// Godot mixes nothing of a player past its max_distance, so nothing there is traced either.
		const float max_distance = player->get_max_distance();
		if (max_distance > 0.0f && ls->sim_distance > max_distance) {
			clear_direct_inputs(ls);
			continue;
		}
		ls->sim_audible = true;
		ls->sim_coords = ipl_coords_from(transform);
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
		iplSourceSetInputs(ls->src.src, IPL_SIMULATIONFLAGS_DIRECT, &inputs);
		ls->direct_in_sim = true;
	}

	IPLSimulationSharedInputs shared_inputs{};
	shared_inputs.listener = listener_coords;
	iplSimulatorSetSharedInputs(global_state.sim, IPL_SIMULATIONFLAGS_DIRECT, &shared_inputs);
	{
		ScopedTimer direct_timer(stat_direct_ms);
		iplSimulatorRunDirect(global_state.sim);
	}

	for (auto ls : local_states) {
		if (!ls->sim_audible) {
			continue;
		}
		IPLSimulationOutputs outputs{};
		iplSourceGetOutputs(ls->src.src, IPL_SIMULATIONFLAGS_DIRECT, &outputs);
		if (ls->cfg.is_occlusion_on) {
			hold_transmission(ls, outputs.direct);
		}
		std::lock_guard<std::mutex> lock(ls->direct_mux);
		ls->direct_outputs = outputs.direct;
		ls->hrtf_direction = ls->sim_direction;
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
	stat_path_srcs.store(num_path_srcs);
	stat_refl_srcs.store(num_refl_srcs);

	// Nothing wants either, so the worker is not woken at all. That keeps the ray tracer off the
	// CPU when the features are unused and leaves the scene free to be mutated without waiting.
	if (num_path_srcs == 0 && num_refl_srcs == 0) {
		return;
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
		iplSimulatorSetSharedInputs(global_state.sim, IPL_SIMULATIONFLAGS_PATHING, &shared_inputs);
	}
	{
		std::unique_lock<std::mutex> lock(refl_mux);
		worker_runs_reflections = num_refl_srcs > 0;
		worker_runs_pathing = num_path_srcs > 0;
		is_refl_thread_processing.store(true);
		cv.notify_one();
	}
	SteamAudio::log(SteamAudio::log_debug, "tick: done");
}

// Same curve for every simulation of a source, so its reflections and paths fall off as its
// direct sound does.
IPLDistanceAttenuationModel SteamAudioServer::distance_model(const LocalSteamAudioState *ls) {
	IPLDistanceAttenuationModel model{};
	model.type = IPL_DISTANCEATTENUATIONTYPE_INVERSEDISTANCE;
	model.minDistance = ls->cfg.min_attn_dist;
	return model;
}

// Worker idle. Never blocks on the audio thread: a pass without fresh impulse responses is
// better than a stall behind a convolution.
void SteamAudioServer::harvest_reflections() {
	if (!global_state.refl_ir_lock.try_lock()) {
		return;
	}
	for (auto ls : local_states) {
		// Not simulated last pass: whatever the simulator still holds is from an older position.
		if (!ls->refl_in_sim || ls->src.player == nullptr || !ls->src.player->is_inside_tree() ||
				!ls->src.player->is_playing()) {
			ls->refl_in_range.store(false);
			continue;
		}
		IPLSimulationOutputs outputs{};
		iplSourceGetOutputs(ls->src.src, IPL_SIMULATIONFLAGS_REFLECTIONS, &outputs);
		ls->refl_outputs = outputs.reflections;
		ls->reverb_time.store(outputs.reflections.reverbTimes[1]);
		ls->refl_in_range.store(true);
	}
	global_state.refl_ir_lock.unlock();
}

// Worker idle. The simulator only has room for max_reflection_sources, so the nearest get it.
// Sources already in get a 10% head start, so two at about the same distance do not trade the
// slot every pass and cut each other's reverb in and out, and one that just won a slot keeps it
// for refl_slot_hold_ms: the player's own footsteps, always nearest, took the slots of the sources
// around them on every step.
int SteamAudioServer::set_reflection_inputs() {
	constexpr uint64_t refl_slot_hold_ms = 1500;
	const uint64_t now = Time::get_singleton()->get_ticks_msec();
	refl_candidates.clear();
	for (auto ls : local_states) {
		if (ls->sim_audible && ls->cfg.is_reflection_on && ls->sim_distance <= ls->cfg.max_refl_dist) {
			float rank = ls->sim_distance;
			if (ls->refl_in_sim) {
				rank = now - ls->refl_slot_since < refl_slot_hold_ms ? -1.0f : rank * 0.9f;
			}
			refl_candidates.emplace_back(rank, ls);
		} else {
			clear_reflection_inputs(ls);
		}
	}
	stat_refl_candidates.store(int(refl_candidates.size()));
	const size_t room = size_t(std::max(SteamAudioConfig::max_num_refl_srcs, 0));
	if (refl_candidates.size() > room) {
		std::sort(refl_candidates.begin(), refl_candidates.end(),
				[](const auto &a, const auto &b) { return a.first < b.first; });
		for (size_t i = room; i < refl_candidates.size(); i++) {
			clear_reflection_inputs(refl_candidates[i].second);
		}
		refl_candidates.resize(room);
	}
	for (auto &candidate : refl_candidates) {
		LocalSteamAudioState *ls = candidate.second;
		IPLSimulationInputs inputs{};
		inputs.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
		inputs.source = ls->sim_coords;
		inputs.distanceAttenuationModel = distance_model(ls);
		// Zero here means "scale the simulated reverb to nothing", which left parametric and
		// hybrid reverb silent.
		inputs.reverbScale[0] = 1.0f;
		inputs.reverbScale[1] = 1.0f;
		inputs.reverbScale[2] = 1.0f;
		inputs.hybridReverbTransitionTime = 1.0f;
		inputs.hybridReverbOverlapPercent = 0.25f;
		if (ls->cfg.is_baked_reverb_on && get_pathing_probes() != nullptr) {
			inputs.baked = IPL_TRUE;
			inputs.bakedDataIdentifier.type = IPL_BAKEDDATATYPE_REFLECTIONS;
			inputs.bakedDataIdentifier.variation = IPL_BAKEDDATAVARIATION_REVERB;
		}
		iplSourceSetInputs(ls->src.src, IPL_SIMULATIONFLAGS_REFLECTIONS, &inputs);
		if (!ls->refl_in_sim) {
			ls->refl_slot_since = now;
		}
		ls->refl_in_sim = true;
	}
	return int(refl_candidates.size());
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

	global_state.sim = create_simulator(
			global_state.ctx, global_state.audio_cfg, scene_cfg);
	global_state.hrtf = create_hrtf(global_state.ctx, global_state.audio_cfg);
	global_state.ambi_enc_effect = create_ambisonics_encode_effect(
			global_state.ctx, global_state.audio_cfg);
	global_state.ambi_dec_effect = create_ambisonics_decode_effect(
			global_state.ctx, global_state.audio_cfg, global_state.hrtf);

	// Any of these can fail on a machine Steam Audio does not support, and every later call
	// would then be made on a null handle. Give up cleanly instead, once.
	if (global_state.ctx == nullptr || global_state.scene == nullptr || global_state.sim == nullptr ||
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

	iplSimulatorSetScene(global_state.sim, global_state.scene);
	iplSimulatorCommit(global_state.sim);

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
		{
			std::unique_lock<std::mutex> lock(this->refl_mux);
			cv.wait(lock, [&] { return is_refl_thread_processing.load() || !is_running.load(); });
			run_reflections = worker_runs_reflections;
			run_pathing = worker_runs_pathing;
		}
		// Woken to shut down: the scene and simulator are about to go.
		if (!is_running.load()) {
			break;
		}
		// Skipping a round after the source list changed is belt and braces: the simulator's own
		// source list is only mutated from remove_source, which parks this thread first, and this
		// thread never touches local_states. It costs one stale pass.
		if (local_states_have_changed.load()) {
			local_states_have_changed.store(false);
			mark_refl_idle();
			continue;
		}
		if (run_reflections) {
			SteamAudio::log(SteamAudio::log_debug, "running reflection sim");
			ScopedTimer refl_timer(stat_refl_ms);
			iplSimulatorRunReflections(global_state.sim);
		}
		if (run_reflections) {
			stat_refl_passes.fetch_add(1);
		}
		if (run_pathing) {
			ScopedTimer pathing_timer(stat_pathing_ms);
			iplSimulatorRunPathing(global_state.sim);
			pathing_passes.fetch_add(1);
		}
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
	std::vector<std::pair<IPLInstancedMesh, IPLMatrix4x4>> transforms;
	{
		std::lock_guard<std::mutex> lock(scene_mux);
		transforms.swap(pending_dynamic_transforms);
	}
	for (auto &pending : transforms) {
		iplInstancedMeshUpdateTransform(pending.first, global_state.scene, pending.second);
	}
	if (!transforms.empty()) {
		scene_needs_commit.store(true);
	}
	if (scene_needs_commit.exchange(false)) {
		iplSceneCommit(global_state.scene);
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

// Worker idle. Pathing traces against the scene (path validation, and the real-time search for
// another route when a baked one is blocked), which with stale probes took 20 ms and more per
// call, so it runs on the worker after the reflections rather than on the game thread.
int SteamAudioServer::set_pathing_inputs() {
	IPLProbeBatch probes = get_pathing_probes();
	int num_path_srcs = 0;
	for (auto ls : local_states) {
		if (probes == nullptr || !ls->sim_audible || !ls->cfg.is_pathing_on) {
			clear_pathing_inputs(ls);
			if (probes == nullptr) {
				ls->path_active.store(false);
			}
			continue;
		}
		IPLSimulationInputs inputs{};
		inputs.flags = IPL_SIMULATIONFLAGS_PATHING;
		inputs.source = ls->sim_coords;
		inputs.distanceAttenuationModel = distance_model(ls);
		inputs.pathingProbes = probes;
		inputs.visRadius = ls->cfg.path_vis_radius;
		inputs.visThreshold = ls->cfg.path_vis_threshold;
		inputs.visRange = ls->cfg.path_vis_range;
		inputs.pathingOrder = ls->cfg.pathing_order;
		// Steam Audio 4.8 checks a baked path against the current scene, and then uses it anyway
		// unless findAlternatePaths sends it back to the path finder. Validation on its own is a
		// no-op, so the two flags move together.
		inputs.enableValidation = ls->cfg.path_validation ? IPL_TRUE : IPL_FALSE;
		inputs.findAlternatePaths = inputs.enableValidation;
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
		std::lock_guard<std::mutex> lock(ls->path_mux);
		for (int i = 0; i < IPL_NUM_BANDS; i++) {
			ls->path_outputs.eqCoeffs[i] = outputs.pathing.eqCoeffs[i];
		}
		float energy = 0.0f;
		for (int i = 0; i < int(ls->path_sh.size()); i++) {
			float coefficient = !kept && i < channels ? ls->path_last[i] : 0.0f;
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
	self->local_states.push_back(ls);
}

void SteamAudioServer::remove_local_state(LocalSteamAudioState *ls) {
	std::lock_guard<std::mutex> lock(tick_mux);
	auto it = std::find(local_states.begin(), local_states.end(), ls);
	if (it == local_states.end()) {
		return;
	}
	local_states.erase(it);
	local_states_have_changed.store(true);
}

void SteamAudioServer::add_static_mesh(IPLStaticMesh mesh) {
	if (!is_global_state_init.load()) {
		static_meshes_to_add.push_back(mesh);
		return;
	}
	wait_for_refl_idle();
	iplStaticMeshAdd(mesh, global_state.scene);
	num_static_meshes++;
	scene_needs_commit.store(true);
}

void SteamAudioServer::remove_static_mesh(IPLStaticMesh mesh) {
	if (!is_global_state_init.load()) {
		auto it = std::find(static_meshes_to_add.begin(), static_meshes_to_add.end(), mesh);
		if (it != static_meshes_to_add.end()) {
			static_meshes_to_add.erase(it);
		}
		return;
	}
	// Removing a mesh frees its acceleration structure, so this must never overlap a running
	// simulation. Unloading a level used to crash the process here.
	wait_for_refl_idle();
	iplStaticMeshRemove(mesh, global_state.scene);
	num_static_meshes--;
	scene_needs_commit.store(true);
}

void SteamAudioServer::add_dynamic_mesh(IPLInstancedMesh mesh) {
	if (!is_global_state_init.load()) {
		SteamAudio::log(SteamAudio::log_error, "Adding a dynamic mesh, but SteamAudio is not initialized.");
		return;
	}
	wait_for_refl_idle();
	dynamic_meshes.push_back(mesh);
	if (dynamic_geometry_hidden) {
		return; // A bake is in progress; the restore will add it.
	}
	iplInstancedMeshAdd(mesh, global_state.scene);
	scene_needs_commit.store(true);
}

void SteamAudioServer::remove_dynamic_mesh(IPLInstancedMesh mesh) {
	if (!is_global_state_init.load()) {
		return; // We've probably already deleted the scene.
	}
	wait_for_refl_idle();
	if (!dynamic_geometry_hidden) {
		iplInstancedMeshRemove(mesh, global_state.scene);
	}
	auto found = std::find(dynamic_meshes.begin(), dynamic_meshes.end(), mesh);
	if (found != dynamic_meshes.end()) {
		dynamic_meshes.erase(found);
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
	scene_needs_commit.store(true);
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

// Queued rather than applied: this is reached from whichever thread first mixes a player,
// including the audio thread, which must never block waiting for the ray tracer.
void SteamAudioServer::add_source(IPLSource source) {
	if (!is_global_state_init.load()) {
		return;
	}
	std::lock_guard<std::mutex> lock(scene_mux);
	pending_sources_to_add.push_back(source);
}

void SteamAudioServer::remove_source(IPLSource source) {
	if (!is_global_state_init.load()) {
		return;
	}
	{
		// A player can go before tick() has added its source, as a world loaded and freed in quick
		// succession does. That source was never in the simulator, and adding it after its release
		// crashed in iplSourceAdd.
		std::lock_guard<std::mutex> lock(scene_mux);
		auto pending = std::find(pending_sources_to_add.begin(), pending_sources_to_add.end(), source);
		if (pending != pending_sources_to_add.end()) {
			pending_sources_to_add.erase(pending);
			return;
		}
	}
	// The caller releases the source right after this, so the removal is committed here rather
	// than deferred: a released source must not still be committed in the simulator.
	wait_for_refl_idle();
	iplSourceRemove(source, global_state.sim);
	iplSimulatorCommit(global_state.sim);
	sim_needs_commit.store(false);
}

SteamAudioServer::SteamAudioServer() {
	self = this;
	is_global_state_init.store(false);
	is_refl_thread_processing.store(false);
	is_running.store(true);
	local_states_have_changed.store(false);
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
	if (is_global_state_init.load() && SteamAudioConfig::scene_type == IPL_SCENETYPE_EMBREE) {
		std::lock_guard<std::mutex> lock(scene_mux);
		kept_static_meshes.push_back(mesh);
		mesh = nullptr;
		return;
	}
	iplStaticMeshRelease(&mesh);
}

void SteamAudioServer::release_instanced_mesh(IPLInstancedMesh &mesh) {
	if (mesh == nullptr) {
		return;
	}
	if (is_global_state_init.load() && SteamAudioConfig::scene_type == IPL_SCENETYPE_EMBREE) {
		std::lock_guard<std::mutex> lock(scene_mux);
		kept_instanced_meshes.push_back(mesh);
		mesh = nullptr;
		return;
	}
	iplInstancedMeshRelease(&mesh);
}

void SteamAudioServer::release_global_state() {
	// Before the scene, which they hold on to.
	for (auto &mesh : kept_static_meshes) {
		iplStaticMeshRelease(&mesh);
	}
	kept_static_meshes.clear();
	for (auto &mesh : kept_instanced_meshes) {
		iplInstancedMeshRelease(&mesh);
	}
	kept_instanced_meshes.clear();
	iplAmbisonicsDecodeEffectRelease(&global_state.ambi_dec_effect);
	iplAmbisonicsEncodeEffectRelease(&global_state.ambi_enc_effect);
	iplHRTFRelease(&global_state.hrtf);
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
	stats["direct_ms"] = stat_direct_ms.load();
	stats["pathing_ms"] = stat_pathing_ms.load();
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
