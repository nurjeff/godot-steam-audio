#ifndef STEAM_AUDIO_H
#define STEAM_AUDIO_H

#include "godot_cpp/variant/transform3d.hpp"
#include <chrono>
#include <phonon.h>
#include <godot_cpp/classes/audio_stream_player3d.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/scene_tree.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

using namespace godot;

VARIANT_ENUM_CAST(IPLAirAbsorptionModelType);
VARIANT_ENUM_CAST(IPLTransmissionType);
VARIANT_ENUM_CAST(IPLReflectionEffectType);
VARIANT_ENUM_CAST(IPLHRTFNormType);

class SteamAudio {
public:
	typedef enum {
		log_debug,
		log_info,
		log_warn,
		log_error
	} GodotSteamAudioLogLevel;

	static void log(GodotSteamAudioLogLevel lvl, const char *str);
};

// Every handle starts null so a failed creation is detectable rather than garbage.
struct GlobalSteamAudioState {
	IPLScene scene = nullptr;
	IPLAudioSettings audio_cfg{};
	IPLContext ctx = nullptr;
	IPLHRTF hrtf = nullptr;
	IPLAmbisonicsEncodeEffect ambi_enc_effect = nullptr;
	IPLAmbisonicsDecodeEffect ambi_dec_effect = nullptr;
	std::vector<float> reverb_eq;
	// Audio thread only.
	std::chrono::steady_clock::time_point last_catch_up{};
	IPLSimulationSettings sim_cfg{};
	// Reflections and pathing, run by the worker. Sources join it only while the worker is idle.
	IPLSimulator sim = nullptr;
	// Direct sound only, run on the game thread alone, so a new source joins it on the next tick
	// instead of after the worker's pass. Until it is simulated, Steam Audio reports a source at full
	// volume and in plain view, and that is how sounds played for their first moments.
	IPLSimulator direct_sim = nullptr;
	// Reflection rays never pass through geometry, so the reverb beyond a closed door, a closet's
	// panels or a ceiling never reached the listener; only the direct line was transmitted. The
	// scout's rays (direct simulation, game thread) find the most transmissive partition nearby
	// with open space behind it, and the leak simulator (reflections, worker) simulates the
	// sources from an ear placed there. Mixed in through that partition's transmission.
	IPLSimulator scout_sim = nullptr;
	// Measures how far doors stand open along the paths; see gap.cpp. Worker.
	IPLSimulator gap_sim = nullptr;
	IPLSimulator leak_sim = nullptr;
	// Per band, what the partition lets through, weighted by how much of the listener's
	// surroundings it makes up; zero without one. Written by tick(), read under listener_mux.
	float leak_eq[IPL_NUM_BANDS] = { 0.0f, 0.0f, 0.0f };
	// Set while the ear moves to another space, so what is heard through the walls fades between them.
	std::atomic<bool> leak_mute{ false };
	// Written by tick(), read by the audio thread for decoding: copy it under listener_mux.
	IPLCoordinateSpace3 listener_coords{};
	std::mutex listener_mux;
	std::mutex refl_ir_lock;
};

// Where a hybrid reverb hands over from the convolved impulse response to the parametric tail.
// Shorter halves the convolution per source; the parametric tail carries the rest.
constexpr float kHybridTransitionSeconds = 0.5f;

struct SteamAudioSource {
	AudioStreamPlayer3D *player = nullptr;
	// Pathing, in the worker's simulator. Light: no reflection buffers.
	IPLSource src = nullptr;
	// Direct sound, in the direct simulator.
	IPLSource direct_src = nullptr;
	// Reflections, in the worker's simulator, only while the source holds or recently held a
	// reflection slot: a reflecting source carries several MB of energy fields and impulse responses.
	IPLSource refl_src = nullptr;
	// Reflections heard from the other side of a partition, in the leak simulator, for the
	// loudest reflecting sources while there is a partition to hear through.
	IPLSource leak_src = nullptr;
};

class SteamAudioPlayer;

// Shared by a player and its playbacks. The audio thread locks this rather than anything the player
// owns: a mix that waited on the lock while the player was being destroyed used to wake up holding a
// mutex in freed memory.
struct SteamAudioPlayerLink {
	std::mutex mux;
	SteamAudioPlayer *player = nullptr;
};

struct SteamAudioSourceConfig {
	float occ_radius;
	int occ_samples;
	int transm_rays;
	float min_attn_dist;
	int ambisonics_order;
	float max_refl_dist;
	bool is_dist_attn_on;
	bool is_air_absorp_on;
	float air_absorption_low;
	float air_absorption_mid;
	float air_absorption_high;
	IPLAirAbsorptionModelType air_absorption_model_type;
	bool is_ambisonics_on;
	bool is_occlusion_on;
	bool is_reflection_on;
	IPLTransmissionType transmission_type;
	bool is_directivity_on;
	float dipole_weight;
	float dipole_power;
	bool is_pathing_on;
	int pathing_order;
	float path_vis_radius;
	float path_vis_threshold;
	float path_vis_range;
	bool path_validation;
	bool is_baked_reverb_on;
	float reflection_mix;
	float hidden_reflection_mix;
	float direct_mix;
	bool reflection_parametric;
};

// Parametric reverb needs the decay times only a Parametric or Hybrid simulator computes, so
// under a Convolution config the request is ignored rather than left silent.
inline IPLReflectionEffectType effective_reflection_type(const SteamAudioSourceConfig &cfg, IPLReflectionEffectType global) {
	return cfg.reflection_parametric && global != IPL_REFLECTIONEFFECTTYPE_CONVOLUTION
			? IPL_REFLECTIONEFFECTTYPE_PARAMETRIC
			: global;
}

struct SteamAudioEffects {
	IPLDirectEffect direct;
	IPLBinauralEffect binaural;
	IPLReflectionEffect refl;
	IPLAmbisonicsDecodeEffect refl_dec;
	// A path renders as a point from the direction it arrives from, like the direct sound: its EQ
	// and gain through a mono direct effect, then the HRTF. Decoding it from first-order
	// ambisonics took 6 to 15 dB off above 1 kHz, the band that says left from right, and the
	// reflections' treble then decided where an occluded source seemed to be.
	IPLDirectEffect path_eq;
	IPLBinauralEffect path_binaural;
	// The leaked reverb: the source through the partition's EQ, then its own reflection effect,
	// added to the reflections before they are decoded. Made and dropped with leak_src.
	IPLDirectEffect leak_eq = nullptr;
	IPLReflectionEffect leak = nullptr;
	// The reflections' own input EQ, for a source heard through the walls it is shut in.
	IPLDirectEffect refl_eq = nullptr;
};

struct LocalSteamAudioBuffers {
	IPLAudioBuffer in;
	IPLAudioBuffer direct;
	IPLAudioBuffer mono;
	IPLAudioBuffer refl_ambi;
	IPLAudioBuffer refl_out;
	IPLAudioBuffer path_mono;
	IPLAudioBuffer path_out;
	IPLAudioBuffer leak_mono;
	IPLAudioBuffer leak_ambi;
	IPLAudioBuffer out;
};

struct LocalSteamAudioState {
	SteamAudioSource src;
	// From the listener to the source, in the listener's own space: what the HRTF takes. It and
	// direct_outputs are written by tick() and copied by the audio thread, both under direct_mux.
	IPLVector3 hrtf_direction{ 0.0f, 0.0f, -1.0f };
	IPLDirectEffectParams direct_outputs{ {} };
	std::mutex direct_mux;
	// Whether direct_outputs were simulated on the last tick for the source as it plays now. A sound
	// that starts holds its first samples until they are.
	std::atomic<bool> direct_fresh{ false };
	// Game thread: in the direct simulator yet, the player's volume, and how loud the source reaches
	// the listener (volume times distance attenuation), which ranks it for the budgets.
	bool direct_added = false;
	float volume_linear = 1.0f;
	float loudness = 0.0f;
	// What of it reaches the listener, all paths together (game thread), and whether it is outside
	// the voice budget or too quiet to hear, so the audio thread plays it silently.
	float audibility = 0.0f;
	std::atomic<bool> voice_virtual{ false };
	// Since when it has been outside the voice budget (Time ticks, ms; 0 inside it).
	uint64_t voice_out_since = 0;
	IPLReflectionEffectParams refl_outputs{ {} };
	LocalSteamAudioBuffers bufs;
	SteamAudioEffects fx;
	SteamAudioSourceConfig cfg;
	std::atomic<bool> refl_in_range{ false };
	// Mid-band RT60 from the last reflection pass, for callers that want to know how much room
	// there is. Only a Parametric or Hybrid simulator produces it; otherwise it stays zero.
	std::atomic<float> reverb_time{ 0.0f };
	// Pathing coefficients are owned by the simulator and rewritten every tick, so the game
	// thread copies them here instead of handing the audio thread a pointer into that memory.
	IPLPathEffectParams path_outputs{};
	std::vector<float> path_sh;
	std::atomic<bool> path_active{ false };
	// Whether the simulator still has pathing inputs for this source. Game thread only.
	bool path_in_sim = false;
	int path_job = -1;
	// Its baked routes were blocked when last looked at, and the pass that last searched for others.
	bool path_blocked = false;
	uint32_t path_searched = 0;
	uint64_t path_blocked_since = 0;
	// The coefficients last read for it, to tell a fresh result from one Steam Audio kept.
	std::vector<float> path_last;
	// The same for reflections and direct sound. The simulator keeps a source's last inputs, so one
	// that played once would otherwise be traced, and count against max_reflection_sources, for good.
	bool refl_in_sim = false;
	bool direct_in_sim = false;
	// When the source last won a reflection slot (Time ticks, ms), so it keeps it for a moment.
	uint64_t refl_slot_since = 0;
	// When it last held one, so refl_src and the reflection effect go once it has not for a while.
	uint64_t refl_last_held = 0;
	// The reflection effect exists only with refl_src. The audio thread reads it, and refl_fx_type,
	// under the global refl_ir_lock.
	IPLReflectionEffectType refl_fx_type = IPL_REFLECTIONEFFECTTYPE_PARAMETRIC;
	// Where the source was for the pass in flight, and for the outputs it holds. A source that stops
	// keeps them, and plays them again at once if it restarts where they were simulated.
	IPLVector3 refl_input_pos{};
	IPLVector3 refl_output_pos{};
	// A change of type waits for the old one to fade out: until then the slot reads as lost.
	uint64_t refl_swap_at = 0;
	// Same for paths: a slot in the path budget, held for a moment once won.
	bool path_slot = false;
	uint64_t path_slot_since = 0;
	// What the occluders let through the last time the line to the source hit one (see tick()).
	// Until then, Steam Audio's generic material.
	float held_transmission[IPL_NUM_BANDS] = { 0.1f, 0.05f, 0.03f };
	// What this tick found, game thread only: whether the source plays within its max_distance,
	// where it is, how far from the listener, and its direction in the listener's space.
	bool sim_audible = false;
	IPLCoordinateSpace3 sim_coords{};
	float sim_distance = 0.0f;
	IPLVector3 sim_direction{ 0.0f, 0.0f, -1.0f };
	// Ambisonic order of the last reflection block, so its tail is decoded the same way.
	int last_refl_order = 0;
	// The leak's outputs, effect type and slot, under refl_ir_lock like the reflections'. Unlike
	// those they are not kept: a leak heard from somewhere the listener no longer is would be wrong.
	IPLReflectionEffectParams leak_outputs{ {} };
	IPLReflectionEffectType leak_fx_type = IPL_REFLECTIONEFFECTTYPE_PARAMETRIC;
	std::atomic<bool> leak_in_range{ false };
	bool leak_in_sim = false;
	uint64_t leak_last_held = 0;
	// A hidden source shut in a small space (a closet, a drawer) rings in the listener's room only
	// through its walls: its reflections are simulated from source_ear, just outside them, and sent
	// through refl_through (per band, under direct_mux; one without walls sends at one). Game thread.
	bool source_ear_valid = false;
	IPLVector3 source_ear{};
	uint64_t source_ear_at = 0;
	float refl_through[IPL_NUM_BANDS] = { 1.0f, 1.0f, 1.0f };
	// The simulator swaps a source's impulse response as its pass ends, not at harvest, so the
	// reverb moves between the source and its ear in silence: ear_mute fades it out, the switch
	// bumps ear_epoch, and it fades back in once a pass from the new place is harvested.
	bool ear_found = false;
	IPLVector3 found_ear{};
	float found_through[IPL_NUM_BANDS] = { 1.0f, 1.0f, 1.0f };
	uint64_t ear_mute_since = 0;
	int ear_epoch = 0;
	int refl_input_epoch = 0;
	int refl_output_epoch = 0;
	std::atomic<bool> ear_mute{ false };
	std::atomic<int> ear_epoch_mix{ 0 };
	void update_ear_mute() { ear_mute.store(ear_mute_since != 0 || refl_output_epoch != ear_epoch); }
	std::mutex path_mux;
};

constexpr int ambisonic_channels_from(int order) {
	return (order + 1) * (order + 1);
}

// The order an ambisonic buffer of this many channels carries. Reflections come back at the
// order the listener asked the simulator for, which need not be the source's own setting.
inline int ambisonic_order_from(int channels) {
	int order = 0;
	while (ambisonic_channels_from(order + 1) <= channels) {
		order++;
	}
	return order;
}

inline IPLVector3 ipl_vec3_from(Vector3 v) { return IPLVector3{ v.x, v.y, v.z }; }

inline IPLCoordinateSpace3 ipl_coords_from(const Transform3D &trf) {
	auto orig = trf.origin;
	auto right = trf.get_basis().get_column(0);
	auto up = trf.get_basis().get_column(1);
	auto fwd = -trf.get_basis().get_column(2);

	IPLCoordinateSpace3 coords;
	coords.origin = ipl_vec3_from(orig);
	coords.right = ipl_vec3_from(right);
	coords.up = ipl_vec3_from(up);
	coords.ahead = ipl_vec3_from(fwd);

	return coords;
}

// Steam Audio reads IPLMatrix4x4 transposed and multiplies column vectors, so the basis
// vectors go across the rows and the translation into the last column. Geometry keeps Godot's
// axes: only orientations are converted, and that is what ipl_coords_from is for.
inline IPLMatrix4x4 ipl_matrix_from(const Transform3D &trf) {
	Vector3 x = trf.basis.get_column(0);
	Vector3 y = trf.basis.get_column(1);
	Vector3 z = trf.basis.get_column(2);
	Vector3 o = trf.origin;
	return IPLMatrix4x4{ {
			{ x.x, y.x, z.x, o.x },
			{ x.y, y.y, z.y, o.y },
			{ x.z, y.z, z.z, o.z },
			{ 0.0f, 0.0f, 0.0f, 1.0f },
	} };
}

inline void handleErr(IPLerror err) {
	switch (err) {
		case IPL_STATUS_SUCCESS:
			return;
		case IPL_STATUS_FAILURE:
			SteamAudio::log(SteamAudio::log_error, "Unspecified error in init");
			return;
		case IPL_STATUS_OUTOFMEMORY:
			SteamAudio::log(SteamAudio::log_error, "Out of memory in init");
			return;
		case IPL_STATUS_INITIALIZATION:
			SteamAudio::log(SteamAudio::log_error, "Failed to handle external dependency in init");
			return;
	}
}

inline int count_nodes_of_class(Node *from, const char *cls) {
	if (from == nullptr) {
		return 0;
	}
	int found = from->get_class() == cls ? 1 : 0;
	for (int i = 0; i < from->get_child_count(); i++) {
		found += count_nodes_of_class(from->get_child(i), cls);
	}
	return found;
}

// The edited scene in the editor, the live tree at runtime.
inline int count_nodes_of_class_in_scene(const Node *node, const char *cls) {
	if (node == nullptr || !node->is_inside_tree()) {
		return 0;
	}
	SceneTree *tree = node->get_tree();
	if (tree == nullptr) {
		return 0;
	}
	Node *root = Engine::get_singleton()->is_editor_hint() ? tree->get_edited_scene_root() : (Node *)tree->get_root();
	return count_nodes_of_class(root, cls);
}

inline void log_callback(IPLLogLevel level, const char *message) {
	SteamAudio::GodotSteamAudioLogLevel godot_log_level;
	switch (level) {
		case IPL_LOGLEVEL_INFO:
			godot_log_level = SteamAudio::GodotSteamAudioLogLevel::log_info;
			break;
		case IPL_LOGLEVEL_WARNING:
			godot_log_level = SteamAudio::GodotSteamAudioLogLevel::log_warn;
			break;
		case IPL_LOGLEVEL_ERROR:
			godot_log_level = SteamAudio::GodotSteamAudioLogLevel::log_error;
			break;
		case IPL_LOGLEVEL_DEBUG:
			godot_log_level = SteamAudio::GodotSteamAudioLogLevel::log_debug;
			break;
		default:
			godot_log_level = SteamAudio::GodotSteamAudioLogLevel::log_info;
			break;
	}
	SteamAudio::log(godot_log_level, String(message).strip_edges().utf8().get_data());
}

#endif
