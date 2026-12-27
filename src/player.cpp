#include "player.hpp"
#include "config.hpp"
#include "godot_cpp/classes/audio_server.hpp"
#include "godot_cpp/classes/engine.hpp"
#include "godot_cpp/core/object.hpp"
#include "godot_cpp/variant/utility_functions.hpp"
#include "server.hpp"
#include "server_init.hpp"
#include "steam_audio.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include "stream.hpp"

void SteamAudioPlayer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("play_stream", "stream", "from_offset", "volume_db", "pitch_scale"), &SteamAudioPlayer::play_stream, DEFVAL(0), DEFVAL(0), DEFVAL(1.0));
	ClassDB::bind_method(D_METHOD("stop_ringing_out"), &SteamAudioPlayer::stop_ringing_out);
	ClassDB::bind_method(D_METHOD("get_inner_stream"), &SteamAudioPlayer::get_inner_stream);
	ClassDB::bind_method(D_METHOD("get_inner_stream_playback"), &SteamAudioPlayer::get_inner_stream_playback);

	ClassDB::bind_method(D_METHOD("is_dist_attn_on"), &SteamAudioPlayer::is_dist_attn_on);
	ClassDB::bind_method(D_METHOD("set_dist_attn_on", "p_dist_attn_on"), &SteamAudioPlayer::set_dist_attn_on);
	ClassDB::bind_method(D_METHOD("get_min_attenuation_distance"), &SteamAudioPlayer::get_min_attenuation_dist);
	ClassDB::bind_method(D_METHOD("set_min_attenuation_distance", "p_min_attenuation_distance"), &SteamAudioPlayer::set_min_attenuation_dist);
	ClassDB::bind_method(D_METHOD("set_max_reflection_distance", "p_max_reflection_distance"), &SteamAudioPlayer::set_max_reflection_dist);
	ClassDB::bind_method(D_METHOD("get_max_reflection_distance"), &SteamAudioPlayer::get_max_reflection_dist);
	ClassDB::bind_method(D_METHOD("is_air_absorp_on"), &SteamAudioPlayer::is_air_absorp_on);
	ClassDB::bind_method(D_METHOD("set_air_absorp_on", "p_air_absorp_on"), &SteamAudioPlayer::set_air_absorp_on);
	ClassDB::bind_method(D_METHOD("set_air_absorption_low", "p_air_absorption_low"), &SteamAudioPlayer::set_air_absorption_low);
	ClassDB::bind_method(D_METHOD("get_air_absorption_low"), &SteamAudioPlayer::get_air_absorption_low);
	ClassDB::bind_method(D_METHOD("set_air_absorption_mid", "p_air_absorption_mid"), &SteamAudioPlayer::set_air_absorption_mid);
	ClassDB::bind_method(D_METHOD("get_air_absorption_mid"), &SteamAudioPlayer::get_air_absorption_mid);
	ClassDB::bind_method(D_METHOD("set_air_absorption_high", "p_air_absorption_high"), &SteamAudioPlayer::set_air_absorption_high);
	ClassDB::bind_method(D_METHOD("get_air_absorption_high"), &SteamAudioPlayer::get_air_absorption_high);
	ClassDB::bind_method(D_METHOD("get_air_absorption_model_type"), &SteamAudioPlayer::get_air_absorption_model_type);
	ClassDB::bind_method(D_METHOD("set_air_absorption_model_type", "p_air_absorption_model_type"), &SteamAudioPlayer::set_air_absorption_model_type);
	ClassDB::bind_method(D_METHOD("is_occlusion_on"), &SteamAudioPlayer::is_occlusion_on);
	ClassDB::bind_method(D_METHOD("set_occlusion_on", "p_occlusion_on"), &SteamAudioPlayer::set_occlusion_on);
	ClassDB::bind_method(D_METHOD("is_reflection_on"), &SteamAudioPlayer::is_reflection_on);
	ClassDB::bind_method(D_METHOD("set_reflection_on", "p_reflection_on"), &SteamAudioPlayer::set_reflection_on);
	ClassDB::bind_method(D_METHOD("is_directivity_on"), &SteamAudioPlayer::is_directivity_on);
	ClassDB::bind_method(D_METHOD("set_directivity_on", "p_directivity_on"), &SteamAudioPlayer::set_directivity_on);
	ClassDB::bind_method(D_METHOD("get_dipole_weight"), &SteamAudioPlayer::get_dipole_weight);
	ClassDB::bind_method(D_METHOD("set_dipole_weight", "p_dipole_weight"), &SteamAudioPlayer::set_dipole_weight);
	ClassDB::bind_method(D_METHOD("get_dipole_power"), &SteamAudioPlayer::get_dipole_power);
	ClassDB::bind_method(D_METHOD("set_dipole_power", "p_dipole_power"), &SteamAudioPlayer::set_dipole_power);
	ClassDB::bind_method(D_METHOD("get_occlusion_radius"), &SteamAudioPlayer::get_occlusion_radius);
	ClassDB::bind_method(D_METHOD("set_occlusion_radius", "p_occlusion_radius"), &SteamAudioPlayer::set_occlusion_radius);
	ClassDB::bind_method(D_METHOD("get_occlusion_samples"), &SteamAudioPlayer::get_occlusion_samples);
	ClassDB::bind_method(D_METHOD("set_occlusion_samples", "p_occlusion_samples"), &SteamAudioPlayer::set_occlusion_samples);
	ClassDB::bind_method(D_METHOD("get_transmission_rays"), &SteamAudioPlayer::get_transmission_rays);
	ClassDB::bind_method(D_METHOD("set_transmission_rays", "p_transmission_rays"), &SteamAudioPlayer::set_transmission_rays);
	ClassDB::bind_method(D_METHOD("get_ambisonics_order"), &SteamAudioPlayer::get_ambisonics_order);
	ClassDB::bind_method(D_METHOD("set_ambisonics_order", "p_ambisonics_order"), &SteamAudioPlayer::set_ambisonics_order);
	ClassDB::bind_method(D_METHOD("is_ambisonics_on"), &SteamAudioPlayer::is_ambisonics_on);
	ClassDB::bind_method(D_METHOD("set_ambisonics_on", "p_ambisonics_on"), &SteamAudioPlayer::set_ambisonics_on);
	ClassDB::bind_method(D_METHOD("is_pathing_on"), &SteamAudioPlayer::is_pathing_on);
	ClassDB::bind_method(D_METHOD("set_pathing_on", "p_pathing_on"), &SteamAudioPlayer::set_pathing_on);
	ClassDB::bind_method(D_METHOD("get_pathing_order"), &SteamAudioPlayer::get_pathing_order);
	ClassDB::bind_method(D_METHOD("set_pathing_order", "p_pathing_order"), &SteamAudioPlayer::set_pathing_order);
	ClassDB::bind_method(D_METHOD("is_path_validation_on"), &SteamAudioPlayer::is_path_validation_on);
	ClassDB::bind_method(D_METHOD("set_path_validation_on", "p_on"), &SteamAudioPlayer::set_path_validation_on);
	ClassDB::bind_method(D_METHOD("get_path_vis_radius"), &SteamAudioPlayer::get_path_vis_radius);
	ClassDB::bind_method(D_METHOD("set_path_vis_radius", "p_v"), &SteamAudioPlayer::set_path_vis_radius);
	ClassDB::bind_method(D_METHOD("get_path_vis_threshold"), &SteamAudioPlayer::get_path_vis_threshold);
	ClassDB::bind_method(D_METHOD("set_path_vis_threshold", "p_v"), &SteamAudioPlayer::set_path_vis_threshold);
	ClassDB::bind_method(D_METHOD("get_path_vis_range"), &SteamAudioPlayer::get_path_vis_range);
	ClassDB::bind_method(D_METHOD("set_path_vis_range", "p_v"), &SteamAudioPlayer::set_path_vis_range);
	ClassDB::bind_method(D_METHOD("is_path_active"), &SteamAudioPlayer::is_path_active);
	ClassDB::bind_method(D_METHOD("is_reflection_active"), &SteamAudioPlayer::is_reflection_active);
	ClassDB::bind_method(D_METHOD("get_debug_state"), &SteamAudioPlayer::get_debug_state);
	ClassDB::bind_method(D_METHOD("get_path_eq"), &SteamAudioPlayer::get_path_eq);
	ClassDB::bind_method(D_METHOD("get_path_level"), &SteamAudioPlayer::get_path_level);
	ClassDB::bind_method(D_METHOD("get_occlusion_level"), &SteamAudioPlayer::get_occlusion_level);
	ClassDB::bind_method(D_METHOD("get_transmission_level"), &SteamAudioPlayer::get_transmission_level);
	ClassDB::bind_method(D_METHOD("get_distance_attenuation_level"), &SteamAudioPlayer::get_distance_attenuation_level);
	ClassDB::bind_method(D_METHOD("is_baked_reverb_on"), &SteamAudioPlayer::is_baked_reverb_on);
	ClassDB::bind_method(D_METHOD("set_baked_reverb_on", "p_on"), &SteamAudioPlayer::set_baked_reverb_on);
	ClassDB::bind_method(D_METHOD("get_reflection_mix"), &SteamAudioPlayer::get_reflection_mix);
	ClassDB::bind_method(D_METHOD("set_reflection_mix", "p_reflection_mix"), &SteamAudioPlayer::set_reflection_mix);
	ClassDB::bind_method(D_METHOD("get_hidden_reflection_mix"), &SteamAudioPlayer::get_hidden_reflection_mix);
	ClassDB::bind_method(D_METHOD("set_hidden_reflection_mix", "p_mix"), &SteamAudioPlayer::set_hidden_reflection_mix);
	ClassDB::bind_method(D_METHOD("get_direct_mix"), &SteamAudioPlayer::get_direct_mix);
	ClassDB::bind_method(D_METHOD("set_direct_mix", "p_direct_mix"), &SteamAudioPlayer::set_direct_mix);
	ClassDB::bind_method(D_METHOD("is_reflection_parametric"), &SteamAudioPlayer::is_reflection_parametric);
	ClassDB::bind_method(D_METHOD("set_reflection_parametric", "p_on"), &SteamAudioPlayer::set_reflection_parametric);
	ClassDB::bind_method(D_METHOD("get_reverb_time"), &SteamAudioPlayer::get_reverb_time);

	ADD_GROUP("Distance Attenuation", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "distance_attenuation"), "set_dist_attn_on", "is_dist_attn_on");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "min_attenuation_distance", PROPERTY_HINT_RANGE, "0.0,100.0,0.1"), "set_min_attenuation_distance", "get_min_attenuation_distance");

	ADD_GROUP("Air Absorption", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "air_absorption"), "set_air_absorp_on", "is_air_absorp_on");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "air_absorption_low", PROPERTY_HINT_RANGE, "0.0,1.0,0.1"), "set_air_absorption_low", "get_air_absorption_low");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "air_absorption_mid", PROPERTY_HINT_RANGE, "0.0,1.0,0.1"), "set_air_absorption_mid", "get_air_absorption_mid");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "air_absorption_high", PROPERTY_HINT_RANGE, "0.0,1.0,0.1"), "set_air_absorption_high", "get_air_absorption_high");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "air_absorption_model", PROPERTY_HINT_ENUM, "Default,Exponential"), "set_air_absorption_model_type", "get_air_absorption_model_type");

	ADD_GROUP("Occlusion and Transmission", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "occlusion"), "set_occlusion_on", "is_occlusion_on");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "occlusion_radius", PROPERTY_HINT_RANGE, "0.0,20.0,0.1"), "set_occlusion_radius", "get_occlusion_radius");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "occlusion_samples", PROPERTY_HINT_RANGE, "0,512,1"), "set_occlusion_samples", "get_occlusion_samples");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "transmission_rays", PROPERTY_HINT_RANGE, "0,512,1"), "set_transmission_rays", "get_transmission_rays");
	ClassDB::bind_method(D_METHOD("get_transmission_type"), &SteamAudioPlayer::get_transmission_type);
	ClassDB::bind_method(D_METHOD("set_transmission_type", "p_transmission_type"), &SteamAudioPlayer::set_transmission_type);
	ADD_PROPERTY(PropertyInfo(Variant::INT, "transmission_type", PROPERTY_HINT_ENUM, "Frequency-Independent,Frequency-Dependent"), "set_transmission_type", "get_transmission_type");

	ADD_GROUP("Ambisonics", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "ambisonics"), "set_ambisonics_on", "is_ambisonics_on");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "ambisonics_order", PROPERTY_HINT_RANGE, "0,5,1"), "set_ambisonics_order", "get_ambisonics_order");

	ADD_GROUP("Reflection", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "reflection"), "set_reflection_on", "is_reflection_on");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "max_reflection_distance", PROPERTY_HINT_RANGE, "0.0,20000.0,0.1"), "set_max_reflection_distance", "get_max_reflection_distance");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "baked_reverb"), "set_baked_reverb_on", "is_baked_reverb_on");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "reflection_mix", PROPERTY_HINT_RANGE, "0.0,2.0,0.01"), "set_reflection_mix", "get_reflection_mix");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "hidden_reflection_mix", PROPERTY_HINT_RANGE, "0.0,2.0,0.01"), "set_hidden_reflection_mix", "get_hidden_reflection_mix");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "direct_mix", PROPERTY_HINT_RANGE, "0.0,1.0,0.01"), "set_direct_mix", "get_direct_mix");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "reflection_parametric"), "set_reflection_parametric", "is_reflection_parametric");

	ADD_GROUP("Pathing", "pathing_");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "pathing"), "set_pathing_on", "is_pathing_on");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "pathing_ambisonics_order", PROPERTY_HINT_RANGE, "0,3,1"), "set_pathing_order", "get_pathing_order");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "pathing_validation"), "set_path_validation_on", "is_path_validation_on");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "pathing_visibility_radius", PROPERTY_HINT_RANGE, "0.1,10.0,0.1"), "set_path_vis_radius", "get_path_vis_radius");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "pathing_visibility_threshold", PROPERTY_HINT_RANGE, "0.0,1.0,0.01"), "set_path_vis_threshold", "get_path_vis_threshold");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "pathing_visibility_range", PROPERTY_HINT_RANGE, "1.0,500.0,1.0,or_greater"), "set_path_vis_range", "get_path_vis_range");

	ADD_GROUP("Directivity", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "directivity"), "set_directivity_on", "is_directivity_on");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "dipole_weight", PROPERTY_HINT_RANGE, "0.0,1.0,0.01"), "set_dipole_weight", "get_dipole_weight");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "dipole_power", PROPERTY_HINT_RANGE, "0.0,4.0,0.01"), "set_dipole_power", "get_dipole_power");
}

SteamAudioPlayer::SteamAudioPlayer() {
	is_local_state_init.store(false);
	can_load_local_state.store(true);
	link->player = this;

	if (Engine::get_singleton()->is_editor_hint()) {
		return;
	}

	auto str = dynamic_cast<SteamAudioStream *>(get_stream().ptr());
	if (str == nullptr) {
		Ref<SteamAudioStream> new_stream;
		new_stream.instantiate();
		new_stream->link = link;
		if (get_stream().ptr() != nullptr) {
			new_stream->set_stream(get_stream());
		}
		this->set_stream(new_stream);
	}
}
SteamAudioPlayer::~SteamAudioPlayer() {
	SteamAudio::log(SteamAudio::log_debug, "destroying player");
	// Held for the whole teardown, so no block is mixing this player while its effects go, and a
	// playback that takes it afterwards finds no player.
	std::lock_guard<std::mutex> lock(link->mux);
	link->player = nullptr;

	// Unregister unconditionally and before anything else. The local state is registered by
	// whichever thread first mixes this player, which can happen while this destructor runs,
	// so gating removal on is_local_state_init could leave a freed player in the server's
	// list. tick() then dereferenced it and crashed the process.
	can_load_local_state.store(false);
	SteamAudioServer::get_singleton()->remove_local_state(&local_state);
	if (!is_local_state_init.load()) {
		return;
	}
	is_local_state_init.store(false);
	auto gs = SteamAudioServer::get_singleton()->get_global_state(false);
	if (gs == nullptr) {
		return;
	}

	// Hands its sources to the server, which releases them between two passes, and takes the
	// reflection effects.
	SteamAudioServer::get_singleton()->release_source_state(&local_state);
	iplDirectEffectRelease(&local_state.fx.direct);
	iplBinauralEffectRelease(&local_state.fx.binaural);
	iplReflectionEffectRelease(&local_state.fx.refl);
	iplAmbisonicsDecodeEffectRelease(&local_state.fx.refl_dec);
	iplDirectEffectRelease(&local_state.fx.path_eq);
	iplBinauralEffectRelease(&local_state.fx.path_binaural);
	iplReflectionEffectRelease(&local_state.fx.leak);
	iplDirectEffectRelease(&local_state.fx.leak_eq);
	iplDirectEffectRelease(&local_state.fx.refl_eq);

	iplAudioBufferFree(gs->ctx, &local_state.bufs.in);
	iplAudioBufferFree(gs->ctx, &local_state.bufs.direct);
	iplAudioBufferFree(gs->ctx, &local_state.bufs.out);
	iplAudioBufferFree(gs->ctx, &local_state.bufs.mono);
	iplAudioBufferFree(gs->ctx, &local_state.bufs.refl_ambi);
	iplAudioBufferFree(gs->ctx, &local_state.bufs.refl_out);
	iplAudioBufferFree(gs->ctx, &local_state.bufs.path_mono);
	iplAudioBufferFree(gs->ctx, &local_state.bufs.path_out);
	iplAudioBufferFree(gs->ctx, &local_state.bufs.leak_mono);
	iplAudioBufferFree(gs->ctx, &local_state.bufs.leak_ambi);
}

// Only ever called by a playback holding the link, which the destructor holds too.
LocalSteamAudioState *SteamAudioPlayer::get_local_state() {
	if (!can_load_local_state.load()) {
		return nullptr;
	}
	if (!is_local_state_init.load()) {
		init_local_state();
	}
	return is_local_state_init.load() ? &local_state : nullptr;
}

// Builds the effects on the game thread when a sound starts. Left to the first mix, it ran inside
// the audio callback (3.4 ms for one source), and a few sounds starting together dropped a block.
// Not on entering the tree: a source's convolution buffers are several MB, and most never play.
void SteamAudioPlayer::prepare_local_state() {
	if (Engine::get_singleton()->is_editor_hint() || is_local_state_init.load() || !can_load_local_state.load()) {
		return;
	}
	std::lock_guard<std::mutex> lock(link->mux);
	if (!is_local_state_init.load() && can_load_local_state.load()) {
		init_local_state();
	}
}

void SteamAudioPlayer::init_local_state() {
	SteamAudio::log(SteamAudio::log_debug, "init local state");
	const auto started = std::chrono::steady_clock::now();
	auto gs = SteamAudioServer::get_singleton()->get_global_state();
	if (gs == nullptr) {
		// Steam Audio is unavailable; the stream falls through to silence and the player keeps
		// behaving as the AudioStreamPlayer3D it is.
		can_load_local_state.store(false);
		return;
	}
	local_state.cfg = cfg;

	// Registering a source changes the simulator, which Steam Audio forbids while a simulation
	// is running. The server queues it and commits in its own safe window: this can run on the
	// audio thread, which must never block on the ray tracer. Pathing only: the reflection source,
	// several MB, is made by the server when this one first wins a reflection slot.
	IPLSourceSettings src_cfg{};
	src_cfg.flags = IPL_SIMULATIONFLAGS_PATHING;
	handleErr(iplSourceCreate(gs->sim, &src_cfg, &local_state.src.src));
	SteamAudioServer::get_singleton()->add_source(local_state.src.src);
	IPLSourceSettings direct_cfg{};
	direct_cfg.flags = IPL_SIMULATIONFLAGS_DIRECT;
	handleErr(iplSourceCreate(gs->direct_sim, &direct_cfg, &local_state.src.direct_src));
	SteamAudioServer::get_singleton()->add_direct_source(local_state.src.direct_src, &local_state);

	// One set of effects per source, not one shared set. Each carries its own overlap-save and
	// filter state, so sharing them bleeds one source's audio into another and scrambles the
	// positioning. This is the memory cost of a source.
	IPLDirectEffectSettings dir_effect_cfg;
	dir_effect_cfg.numChannels = 2;
	handleErr(iplDirectEffectCreate(gs->ctx, &gs->audio_cfg, &dir_effect_cfg, &local_state.fx.direct));

	IPLBinauralEffectSettings binaural_cfg{};
	binaural_cfg.hrtf = gs->hrtf;
	handleErr(iplBinauralEffectCreate(gs->ctx, &gs->audio_cfg, &binaural_cfg, &local_state.fx.binaural));

	// The reflection effect comes with the reflection source, from the server.
	local_state.fx.refl = nullptr;

	IPLDirectEffectSettings path_eq_cfg{};
	path_eq_cfg.numChannels = 1;
	handleErr(iplDirectEffectCreate(gs->ctx, &gs->audio_cfg, &path_eq_cfg, &local_state.fx.path_eq));
	handleErr(iplBinauralEffectCreate(gs->ctx, &gs->audio_cfg, &binaural_cfg, &local_state.fx.path_binaural));
	handleErr(iplDirectEffectCreate(gs->ctx, &gs->audio_cfg, &path_eq_cfg, &local_state.fx.refl_eq));
	local_state.path_sh.assign(ambisonic_channels_from(SteamAudioConfig::max_ambisonics_order), 0.0f);

	local_state.fx.refl_dec = create_ambisonics_decode_effect(
			gs->ctx, gs->audio_cfg, gs->hrtf);

	handleErr(iplAudioBufferAllocate(gs->ctx, 2, gs->audio_cfg.frameSize, &local_state.bufs.in));
	handleErr(iplAudioBufferAllocate(gs->ctx, 2, gs->audio_cfg.frameSize, &local_state.bufs.direct));
	handleErr(iplAudioBufferAllocate(gs->ctx, 2, gs->audio_cfg.frameSize, &local_state.bufs.out));
	handleErr(iplAudioBufferAllocate(gs->ctx, 1, gs->audio_cfg.frameSize, &local_state.bufs.mono));
	handleErr(iplAudioBufferAllocate(gs->ctx, ambisonic_channels_from(SteamAudioConfig::max_ambisonics_order), gs->audio_cfg.frameSize, &local_state.bufs.refl_ambi));
	handleErr(iplAudioBufferAllocate(gs->ctx, 2, gs->audio_cfg.frameSize, &local_state.bufs.refl_out));
	handleErr(iplAudioBufferAllocate(gs->ctx, 1, gs->audio_cfg.frameSize, &local_state.bufs.path_mono));
	handleErr(iplAudioBufferAllocate(gs->ctx, 2, gs->audio_cfg.frameSize, &local_state.bufs.path_out));
	handleErr(iplAudioBufferAllocate(gs->ctx, 1, gs->audio_cfg.frameSize, &local_state.bufs.leak_mono));
	handleErr(iplAudioBufferAllocate(gs->ctx, ambisonic_channels_from(SteamAudioConfig::max_ambisonics_order), gs->audio_cfg.frameSize, &local_state.bufs.leak_ambi));
	local_state.src.player = this;

	SteamAudio::log(SteamAudio::log_debug, "init local state done");

	SteamAudioServer::get_singleton()->add_local_state(&this->local_state);
	is_local_state_init.store(true);
	SteamAudioServer::get_singleton()->note_source_init(
			std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - started).count());
}

void SteamAudioPlayer::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE:
			ready_internal();
			// Leaving the tree took it off the server's list, and a reparented player comes back.
			if (!Engine::get_singleton()->is_editor_hint() && is_local_state_init.load()) {
				SteamAudioServer::get_singleton()->add_local_state(&local_state);
			}
			break;
		case NOTIFICATION_EXIT_TREE:
			// Unconditional: see the destructor. Removal is idempotent.
			if (!Engine::get_singleton()->is_editor_hint()) {
				SteamAudioServer::get_singleton()->remove_local_state(&local_state);
			}
			break;
		case NOTIFICATION_PROCESS:
			process_internal(get_process_delta_time());
			break;
		case NOTIFICATION_PREDELETE:
			// Godot clears the resource cache before tearing down the audio server, so a
			// playback still holding the audio file is reported as a resource still in use at
			// exit. Predelete rather than exit-tree: a node that leaves and re-enters the tree
			// keeps its stream.
			// has_stream_playback rather than is_playing: by predelete the player has already
			// been deactivated, yet the audio server can still hold the playback, and asking an
			// inactive player for its playback is an error.
			if (has_stream_playback()) {
				if (auto playback = dynamic_cast<SteamAudioStreamPlayback *>(get_stream_playback().ptr())) {
					playback->release_inner();
				}
			}
			if (auto outer = dynamic_cast<SteamAudioStream *>(get_stream().ptr())) {
				outer->set_stream(Ref<AudioStream>());
			}
			break;
	}
}

void SteamAudioPlayer::ready_internal() {
	set_process(true);

	set_panning_strength(0.0f);
	if (cfg.is_dist_attn_on) {
		set_attenuation_model(ATTENUATION_DISABLED);
	}
	// Godot dampens 3D audio above 5 kHz by default, which sits on top of everything Steam
	// Audio renders and just sounds muffled. Air absorption is Steam Audio's job.
	set_attenuation_filter_cutoff_hz(max_filter_cutoff());

	if (Engine::get_singleton()->is_editor_hint()) {
		return;
	}

	auto str = dynamic_cast<SteamAudioStream *>(get_stream().ptr());
	// duplicate() copies the stream property too, and the original's stream only plays through the original.
	if (str == nullptr || str->link != link) {
		if (is_autoplay_enabled()) {
			stop();
		}
		Ref<SteamAudioStream> new_stream;
		new_stream.instantiate();
		if (str != nullptr) {
			new_stream->set_stream(str->get_stream());
		} else if (get_stream().ptr() != nullptr) {
			new_stream->set_stream(get_stream());
		}
		set_stream(new_stream);
		str = new_stream.ptr();
		str->link = link;
		if (is_autoplay_enabled()) {
			play();
		}
	}

	if (cfg.ambisonics_order > SteamAudioConfig::max_ambisonics_order) {
		cfg.ambisonics_order = SteamAudioConfig::max_ambisonics_order;
	}
	if (cfg.occ_samples > SteamAudioConfig::max_num_occ_samples) {
		cfg.occ_samples = SteamAudioConfig::max_num_occ_samples;
	}
}

// A cutoff at or above Nyquist turns Godot's 3D filter into NaNs, which silence the whole bus
// (16 and 22 kHz devices, e.g. Bluetooth headsets). 20.5 kHz is this fraction of 44.1 kHz.
float SteamAudioPlayer::max_filter_cutoff() {
	return std::min(20500.0f, 0.465f * float(AudioServer::get_singleton()->get_mix_rate()));
}

void SteamAudioPlayer::process_internal(double delta) {
	// Every frame: the device, and its rate, can change mid-session.
	const float cutoff = max_filter_cutoff();
	if (get_attenuation_filter_cutoff_hz() > cutoff) {
		set_attenuation_filter_cutoff_hz(cutoff);
	}
	if (SteamAudioServer::get_singleton()->is_unavailable()) {
		// The stream plays dry, so Godot's own panning and distance curve come back.
		if (!has_fallen_back) {
			has_fallen_back = true;
			set_panning_strength(1.0f);
			if (cfg.is_dist_attn_on && get_attenuation_model() == ATTENUATION_DISABLED) {
				set_attenuation_model(ATTENUATION_INVERSE_DISTANCE);
			}
		}
		return;
	}
	if (get_panning_strength() > 0.0f) {
		// Godot defaults this to 1.0 and Steam Audio does its own panning, so this is simply
		// taken over rather than reported: warning about it fired on every untouched node.
		set_panning_strength(0.0f);
	}
	if (cfg.is_dist_attn_on && get_attenuation_model() != ATTENUATION_DISABLED) {
		// Steam Audio's curve replaces Godot's rather than stacking with it. That is now the
		// default, so only speak up when an author's deliberate choice is being overridden.
		if (!has_warned_attenuation && get_attenuation_model() != ATTENUATION_INVERSE_DISTANCE) {
			UtilityFunctions::push_warning(vformat(
					"[godot-steam-audio] %s: Steam Audio's distance attenuation replaces Godot's, so the "
					"attenuation model set on this node is being disabled. Turn off distance_attenuation "
					"to use Godot's curve instead.",
					get_name()));
			has_warned_attenuation = true;
		}
		set_attenuation_model(ATTENUATION_DISABLED);
	}

	if (!is_local_state_init.load() && is_playing()) {
		prepare_local_state();
	}

	// Sync cfg changes (e.g. runtime property toggles) into local_state.cfg.
	// local_state.cfg is a copy made at init time, so setters must be reflected here.
	if (is_local_state_init.load() && cfg_dirty.exchange(false)) {
		std::lock_guard<std::mutex> lock(link->mux);
		local_state.cfg = cfg;
	}
}

void SteamAudioPlayer::play_stream(const Ref<AudioStream> &p_stream, float p_from_offset, float p_volume_db, float p_pitch_scale) {
	if (p_stream.is_null()) {
		SteamAudio::log(SteamAudio::log_warn, "Tried to play a null stream, won't play anything.");
		return;
	}

	prepare_local_state();
	if (this->is_playing()) {
		this->stop();
	}
	// The volume and pitch arguments used to be accepted and then dropped on the floor.
	this->set_volume_db(p_volume_db);
	this->set_pitch_scale(p_pitch_scale);
	this->play();

	auto str = dynamic_cast<SteamAudioStream *>(get_stream().ptr());
	if (str == nullptr) {
		SteamAudio::log(SteamAudio::log_warn,
						"Tried to get an inner stream from a SteamAudioPlayer, but its outer stream is not a SteamAudioStream. Returning null.");
		return;
	}
	str->set_stream(p_stream);

	auto playback_ptr = dynamic_cast<SteamAudioStreamPlayback *>(get_stream_playback().ptr());
	if (playback_ptr == nullptr) {
		SteamAudio::log(SteamAudio::log_warn,
						"Tried to play a new stream on SteamAudioPlayer, but this player's outer stream was not a SteamAudioStream. Will not play anything.");
		this->stop();
		return;
	}

	playback_ptr->play_stream(p_stream, p_from_offset, p_volume_db, p_pitch_scale);
}

void SteamAudioPlayer::stop_ringing_out() {
	auto playback = dynamic_cast<SteamAudioStreamPlayback *>(get_stream_playback().ptr());
	if (playback == nullptr) {
		stop();
		return;
	}
	playback->begin_tail();
}

Ref<AudioStream> SteamAudioPlayer::get_inner_stream() {
	auto str = dynamic_cast<SteamAudioStream *>(get_stream().ptr());
	if (str == nullptr) {
		SteamAudio::log(SteamAudio::log_warn,
						"Tried to get an inner stream from a SteamAudioPlayer, but its outer stream is not a SteamAudioStream. Returning null.");
		Ref<AudioStream> null_str;
		return null_str;
	}

	return str->get_stream();
}

Ref<AudioStreamPlayback> SteamAudioPlayer::get_inner_stream_playback() {
	auto spb = dynamic_cast<SteamAudioStreamPlayback *>(get_stream_playback().ptr());
	if (spb == nullptr) {
		SteamAudio::log(SteamAudio::log_warn,
						"Tried to get an inner stream playback from a SteamAudioPlayer, but its outer stream playback is not a SteamAudioStreamPlayback (or the player may not be playing audio). Returning null.");
		Ref<AudioStreamPlayback> null_pb;
		return null_pb;
	}

	return spb->get_stream_playback();
}

float SteamAudioPlayer::get_occlusion_radius() { return cfg.occ_radius; }
void SteamAudioPlayer::set_occlusion_radius(float p_occlusion_radius) { cfg.occ_radius = p_occlusion_radius; cfg_dirty.store(true); }
int SteamAudioPlayer::get_occlusion_samples() { return cfg.occ_samples; }
void SteamAudioPlayer::set_occlusion_samples(int p_occlusion_samples) { cfg.occ_samples = p_occlusion_samples; cfg_dirty.store(true); }
int SteamAudioPlayer::get_transmission_rays() { return cfg.transm_rays; }
void SteamAudioPlayer::set_transmission_rays(int p_transmission_rays) { cfg.transm_rays = p_transmission_rays; cfg_dirty.store(true); }
float SteamAudioPlayer::get_min_attenuation_dist() { return cfg.min_attn_dist; }
void SteamAudioPlayer::set_min_attenuation_dist(float p_min_attenuation_dist) { cfg.min_attn_dist = p_min_attenuation_dist; cfg_dirty.store(true); }
int SteamAudioPlayer::get_ambisonics_order() { return cfg.ambisonics_order; }
void SteamAudioPlayer::set_ambisonics_order(int p_ambisonics_order) {
	cfg.ambisonics_order = std::min(p_ambisonics_order, SteamAudioConfig::max_ambisonics_order);
	cfg_dirty.store(true);
}
float SteamAudioPlayer::get_max_reflection_dist() { return cfg.max_refl_dist; }
void SteamAudioPlayer::set_max_reflection_dist(float p_max_reflection_dist) { cfg.max_refl_dist = p_max_reflection_dist; cfg_dirty.store(true); }

bool SteamAudioPlayer::is_dist_attn_on() { return cfg.is_dist_attn_on; }
void SteamAudioPlayer::set_dist_attn_on(bool p_dist_attn_on) { cfg.is_dist_attn_on = p_dist_attn_on; cfg_dirty.store(true); }

bool SteamAudioPlayer::is_air_absorp_on() { return cfg.is_air_absorp_on; }
void SteamAudioPlayer::set_air_absorp_on(bool p_air_absorp_on) { cfg.is_air_absorp_on = p_air_absorp_on; cfg_dirty.store(true); }
float SteamAudioPlayer::get_air_absorption_low() { return cfg.air_absorption_low; }
void SteamAudioPlayer::set_air_absorption_low(float p_air_absorption_low) { cfg.air_absorption_low = p_air_absorption_low; cfg_dirty.store(true); }
float SteamAudioPlayer::get_air_absorption_mid() { return cfg.air_absorption_mid; }
void SteamAudioPlayer::set_air_absorption_mid(float p_air_absorption_mid) { cfg.air_absorption_mid = p_air_absorption_mid; cfg_dirty.store(true); }
float SteamAudioPlayer::get_air_absorption_high() { return cfg.air_absorption_high; }
void SteamAudioPlayer::set_air_absorption_high(float p_air_absorption_high) { cfg.air_absorption_high = p_air_absorption_high; cfg_dirty.store(true); }
IPLAirAbsorptionModelType SteamAudioPlayer::get_air_absorption_model_type() { return cfg.air_absorption_model_type; }
void SteamAudioPlayer::set_air_absorption_model_type(IPLAirAbsorptionModelType p_air_absorption_model_type) { cfg.air_absorption_model_type = p_air_absorption_model_type; cfg_dirty.store(true); }

bool SteamAudioPlayer::is_reflection_on() { return cfg.is_reflection_on; }
void SteamAudioPlayer::set_reflection_on(bool p_reflection_on) { cfg.is_reflection_on = p_reflection_on; cfg_dirty.store(true); }
bool SteamAudioPlayer::is_occlusion_on() { return cfg.is_occlusion_on; }
void SteamAudioPlayer::set_occlusion_on(bool p_occlusion_on) { cfg.is_occlusion_on = p_occlusion_on; cfg_dirty.store(true); }

bool SteamAudioPlayer::is_pathing_on() { return cfg.is_pathing_on; }
void SteamAudioPlayer::set_pathing_on(bool p_pathing_on) { cfg.is_pathing_on = p_pathing_on; cfg_dirty.store(true); }
int SteamAudioPlayer::get_pathing_order() { return cfg.pathing_order; }
void SteamAudioPlayer::set_pathing_order(int p_pathing_order) {
	cfg.pathing_order = std::clamp(p_pathing_order, 0, SteamAudioConfig::max_ambisonics_order);
	cfg_dirty.store(true);
}
bool SteamAudioPlayer::is_path_validation_on() { return cfg.path_validation; }
void SteamAudioPlayer::set_path_validation_on(bool p_on) { cfg.path_validation = p_on; cfg_dirty.store(true); }
float SteamAudioPlayer::get_path_vis_radius() { return cfg.path_vis_radius; }
void SteamAudioPlayer::set_path_vis_radius(float p_v) { cfg.path_vis_radius = p_v; cfg_dirty.store(true); }
float SteamAudioPlayer::get_path_vis_threshold() { return cfg.path_vis_threshold; }
void SteamAudioPlayer::set_path_vis_threshold(float p_v) { cfg.path_vis_threshold = p_v; cfg_dirty.store(true); }
float SteamAudioPlayer::get_path_vis_range() { return cfg.path_vis_range; }
void SteamAudioPlayer::set_path_vis_range(float p_v) { cfg.path_vis_range = p_v; cfg_dirty.store(true); }
Vector3 SteamAudioPlayer::get_path_eq() {
	if (!is_local_state_init.load()) {
		return Vector3();
	}
	std::lock_guard<std::mutex> lock(local_state.path_mux);
	return Vector3(local_state.path_outputs.eqCoeffs[0], local_state.path_outputs.eqCoeffs[1], local_state.path_outputs.eqCoeffs[2]);
}

bool SteamAudioPlayer::is_path_active() {
	return is_local_state_init.load() && local_state.path_active.load();
}

// Whether the source holds a reflection slot and its reverb is fresh.
bool SteamAudioPlayer::is_reflection_active() {
	return is_local_state_init.load() && local_state.refl_in_range.load();
}

// Game thread; for probes. Fields written by the tick on this same thread, or atomics.
Dictionary SteamAudioPlayer::get_debug_state() {
	Dictionary d;
	if (!is_local_state_init.load()) {
		return d;
	}
	LocalSteamAudioState &ls = local_state;
	d["refl_type"] = int(ls.refl_fx_type);
	d["refl_fx"] = ls.fx.refl != nullptr;
	d["leak_fx"] = ls.fx.leak != nullptr;
	d["leak_in_range"] = ls.leak_in_range.load();
	d["source_ear"] = ls.source_ear_valid ? Variant(Vector3(ls.source_ear.x, ls.source_ear.y, ls.source_ear.z)) : Variant();
	d["refl_in_range"] = ls.refl_in_range.load();
	d["refl_in_sim"] = ls.refl_in_sim;
	d["refl_swap"] = ls.refl_swap_at != 0;
	d["path_active"] = ls.path_active.load();
	d["path_slot"] = ls.path_slot;
	d["virtual"] = ls.voice_virtual.load();
	d["loudness"] = ls.loudness;
	d["audibility"] = ls.audibility;
	return d;
}

float SteamAudioPlayer::get_occlusion_level() {
	if (!is_local_state_init.load()) {
		return 0.0f;
	}
	return local_state.direct_outputs.occlusion;
}

float SteamAudioPlayer::get_transmission_level() {
	if (!is_local_state_init.load()) {
		return 0.0f;
	}
	const float *t = local_state.direct_outputs.transmission;
	return (t[0] + t[1] + t[2]) / 3.0f;
}

float SteamAudioPlayer::get_distance_attenuation_level() {
	if (!is_local_state_init.load()) {
		return 0.0f;
	}
	return local_state.direct_outputs.distanceAttenuation;
}

float SteamAudioPlayer::get_path_level() {
	if (!is_local_state_init.load()) {
		return 0.0f;
	}
	std::lock_guard<std::mutex> lock(local_state.path_mux);
	// The omnidirectional coefficient over its basis value is the summed gain of the routes; the
	// rest only says where they come from.
	constexpr float y00 = 0.28209479f;
	return local_state.path_sh.empty() ? 0.0f : std::max(local_state.path_sh[0], 0.0f) / y00;
}

bool SteamAudioPlayer::is_baked_reverb_on() { return cfg.is_baked_reverb_on; }
void SteamAudioPlayer::set_baked_reverb_on(bool p_on) { cfg.is_baked_reverb_on = p_on; cfg_dirty.store(true); }
float SteamAudioPlayer::get_reflection_mix() { return cfg.reflection_mix; }
void SteamAudioPlayer::set_reflection_mix(float p_reflection_mix) { cfg.reflection_mix = CLAMP(p_reflection_mix, 0.0f, 2.0f); cfg_dirty.store(true); }
float SteamAudioPlayer::get_hidden_reflection_mix() { return cfg.hidden_reflection_mix; }
void SteamAudioPlayer::set_hidden_reflection_mix(float p_mix) { cfg.hidden_reflection_mix = CLAMP(p_mix, 0.0f, 2.0f); cfg_dirty.store(true); }
float SteamAudioPlayer::get_direct_mix() { return cfg.direct_mix; }
void SteamAudioPlayer::set_direct_mix(float p_direct_mix) { cfg.direct_mix = CLAMP(p_direct_mix, 0.0f, 1.0f); cfg_dirty.store(true); }
bool SteamAudioPlayer::is_reflection_parametric() { return cfg.reflection_parametric; }
float SteamAudioPlayer::get_reverb_time() { return is_local_state_init.load() ? local_state.reverb_time.load() : 0.0f; }
void SteamAudioPlayer::set_reflection_parametric(bool p_on) { cfg.reflection_parametric = p_on; cfg_dirty.store(true); }

IPLTransmissionType SteamAudioPlayer::get_transmission_type() { return cfg.transmission_type; }
void SteamAudioPlayer::set_transmission_type(IPLTransmissionType p_transmission_type) { cfg.transmission_type = p_transmission_type; cfg_dirty.store(true); }

bool SteamAudioPlayer::is_directivity_on() { return cfg.is_directivity_on; }
void SteamAudioPlayer::set_directivity_on(bool p_directivity_on) { cfg.is_directivity_on = p_directivity_on; cfg_dirty.store(true); }
float SteamAudioPlayer::get_dipole_weight() { return cfg.dipole_weight; }
void SteamAudioPlayer::set_dipole_weight(float p_dipole_weight) { cfg.dipole_weight = p_dipole_weight; cfg_dirty.store(true); }
float SteamAudioPlayer::get_dipole_power() { return cfg.dipole_power; }
void SteamAudioPlayer::set_dipole_power(float p_dipole_power) { cfg.dipole_power = p_dipole_power; cfg_dirty.store(true); }

bool SteamAudioPlayer::is_ambisonics_on() { return cfg.is_ambisonics_on; }
void SteamAudioPlayer::set_ambisonics_on(bool p_ambisonics_on) { cfg.is_ambisonics_on = p_ambisonics_on; cfg_dirty.store(true); }

PackedStringArray SteamAudioPlayer::_get_configuration_warnings() const {
	PackedStringArray res;

	if (cfg.ambisonics_order > SteamAudioConfig::max_ambisonics_order) {
		res.push_back("Ambisonics order exceeds the maximum set in SteamAudioConfig, and will be clamped at runtime.");
	}
	if (cfg.occ_samples > SteamAudioConfig::max_num_occ_samples) {
		res.push_back("Occlusion samples exceed the maximum set in SteamAudioConfig, and will be clamped at runtime.");
	}
	if (cfg.is_dist_attn_on && get_attenuation_model() != ATTENUATION_DISABLED
			&& get_attenuation_model() != ATTENUATION_INVERSE_DISTANCE) {
		res.push_back("Steam Audio distance attenuation is on, so the attenuation model chosen here is ignored and set to Disabled at runtime. Turn distance_attenuation off to use Godot's curve.");
	}

	return res;
}
