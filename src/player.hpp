#ifndef STEAM_AUDIO_PLAYER_H
#define STEAM_AUDIO_PLAYER_H

#include <godot_cpp/variant/dictionary.hpp>
#include "godot_cpp/classes/audio_stream.hpp"
#include "godot_cpp/classes/wrapped.hpp"
#include "steam_audio.hpp"
#include <phonon.h>
#include <godot_cpp/classes/audio_stream_player3d.hpp>

using namespace godot;

class SteamAudioPlayer : public AudioStreamPlayer3D {
	GDCLASS(SteamAudioPlayer, AudioStreamPlayer3D);

private:
	// The authored settings. process_internal copies them into the local state whenever a setter
	// marks them dirty, which is what makes the properties adjustable at runtime.
	SteamAudioSourceConfig cfg{
		// The sphere the volumetric occlusion test models the source as. It doubles as the width
		// of the shadow edge, so it trades physical source size against how abruptly a source
		// disappears when the sightline breaks. Measured stepping past a door jamb at 10 cm:
		//   1 m  ramp over 40 cm, worst step 9.2 dB
		//   2 m  ramp over 70 cm, worst step 7.1 dB
		//   3 m  ramp over 90 cm, worst step 6.7 dB, but only 0.95 occluded with a clear
		//        sightline, and a 0.05 tail long past the wall
		// 4 m, the old default, never occluded past 0.50: half the direct sound leaked through
		// the wall for ever. 2 m is the widest that still reaches both 1.0 and 0.0.
		2.0f, // occ_radius
		32, // occ_samples
		16, // transm_rays
		// A reference distance, not a floor on audibility. With distance attenuation on by
		// default, leaving this at zero let the inverse-distance curve run away at point
		// blank: 0.1 m measured +20 dB against 1 m and peaked at 2.16, well past clipping.
		1.0f, // min_attn_dist
		1, // ambisonics_order
		10000.0f, // max_refl_dist
		// A 3D source that does not get quieter with distance is nobody's intent. Turning this
		// on switches Godot's own attenuation off, so the two never stack.
		true, // is_dist_attn_on
		false, // is_air_absorp_on
		0.9, // air_absorption_low
		0.7, // air_absorption_mid
		0.5, // air_absorption_high
		IPLAirAbsorptionModelType::IPL_AIRABSORPTIONTYPE_DEFAULT, // air_absorption_model_type
		true, // is_ambisonics_on
		true, // is_occlusion_on
		false, // is_reflection_on
		IPLTransmissionType::IPL_TRANSMISSIONTYPE_FREQDEPENDENT, // transmission_type
		false, // is_directivity_on
		0.0f, // dipole_weight
		1.0f, // dipole_power
		// Free until a probe batch exists: with no baked paths the simulator skips this source
		// entirely. Once probes are baked it is what keeps an occluded source from dropping off
		// a cliff, so defaulting it off meant baking probes and hearing no difference.
		true, // is_pathing_on
		1, // pathing_order
		1.0f, // path_vis_radius
		0.1f, // path_vis_threshold
		50.0f, // path_vis_range
		true, // path_validation
		false, // is_baked_reverb_on
		// Simulated reflections arrive at their physically correct level, and for speech that
		// reads as too much: the Unity and FMOD integrations expose the same knob for it.
		1.0f, // reflection_mix
		// Around a corner most of what arrives is reverb. At a voice's taste setting for being in view,
		// one from the cellar came up the stairs drier than it sounds next to the speaker. Much above
		// this, stepping out of view made it louder.
		0.7f, // hidden_reflection_mix
		// Zero leaves only what the room adds: a listener's own voice as reflections, for one.
		1.0f, // direct_mix
		// Render this source's reflections as parametric reverb: a diffuse tail from the room's
		// decay times, with no discrete first reflections. For a source at the listener those are
		// a clean copy of the sound a few milliseconds late, which reads as playback, not a room.
		// Needs SteamAudioConfig.reflection_type Hybrid or Parametric, and is read when the
		// source enters the tree.
		false // reflection_parametric
	};

	LocalSteamAudioState local_state;
	std::shared_ptr<SteamAudioPlayerLink> link = std::make_shared<SteamAudioPlayerLink>();
	std::atomic<bool> is_local_state_init;
	std::atomic<bool> can_load_local_state;
	std::atomic<bool> cfg_dirty{false};
	bool has_warned_attenuation = false;
	bool has_fallen_back = false;

	void init_local_state();
	void prepare_local_state();
	static float max_filter_cutoff();

protected:
	static void _bind_methods();

public:
	SteamAudioPlayer();
	~SteamAudioPlayer();
	void ready_internal();
	void process_internal(double delta);
	void _notification(int p_what);

	LocalSteamAudioState *get_local_state();

	float get_occlusion_radius();
	void set_occlusion_radius(float p_occlusion_radius);
	int get_occlusion_samples();
	void set_occlusion_samples(int p_occlusion_samples);
	int get_transmission_rays();
	void set_transmission_rays(int p_transmission_rays);
	float get_min_attenuation_dist();
	void set_min_attenuation_dist(float p_min_attenuation_dist);
	int get_ambisonics_order();
	void set_ambisonics_order(int p_ambisonics_order);
	float get_max_reflection_dist();
	void set_max_reflection_dist(float p_max_reflection_dist);

	bool is_dist_attn_on();
	void set_dist_attn_on(bool p_dist_attn_on);

	bool is_air_absorp_on();
	void set_air_absorp_on(bool p_air_absorp_on);
	float get_air_absorption_low();
	void set_air_absorption_low(float p_air_absorption_low);
	float get_air_absorption_mid();
	void set_air_absorption_mid(float p_air_absorption_mid);
	float get_air_absorption_high();
	void set_air_absorption_high(float p_air_absorption_high);
	IPLAirAbsorptionModelType get_air_absorption_model_type();
	void set_air_absorption_model_type(IPLAirAbsorptionModelType p_air_absorption_model_type);

	bool is_reflection_on();
	void set_reflection_on(bool p_reflection_on);

	bool is_occlusion_on();
	void set_occlusion_on(bool p_occlusion_on);

	IPLTransmissionType get_transmission_type();
	void set_transmission_type(IPLTransmissionType p_transmission_type);

	bool is_directivity_on();
	void set_directivity_on(bool p_directivity_on);
	float get_dipole_weight();
	void set_dipole_weight(float p_dipole_weight);
	float get_dipole_power();
	void set_dipole_power(float p_dipole_power);

	bool is_ambisonics_on();
	void set_ambisonics_on(bool p_ambisonics_on);

	bool is_pathing_on();
	void set_pathing_on(bool p_pathing_on);
	int get_pathing_order();
	void set_pathing_order(int p_pathing_order);
	bool is_path_validation_on();
	void set_path_validation_on(bool p_on);
	float get_path_vis_radius();
	void set_path_vis_radius(float p_v);
	float get_path_vis_threshold();
	void set_path_vis_threshold(float p_v);
	float get_path_vis_range();
	void set_path_vis_range(float p_v);
	bool is_baked_reverb_on();
	void set_baked_reverb_on(bool p_on);
	float get_reflection_mix();
	void set_reflection_mix(float p_reflection_mix);
	float get_hidden_reflection_mix();
	void set_hidden_reflection_mix(float p_mix);
	float get_direct_mix();
	void set_direct_mix(float p_direct_mix);
	bool is_reflection_parametric();
	void set_reflection_parametric(bool p_on);
	float get_reverb_time();

	// Whether the simulation found a route to the listener this frame, and how much energy it
	// carries. Read-only; the point is to be able to see pathing working.
	bool is_path_active();
	bool is_reflection_active();
	Dictionary get_debug_state();
	Vector3 get_path_eq();
	float get_path_level();
	// What the simulation last computed for the direct path, so the shape of an occlusion
	// transition can be seen rather than guessed at.
	float get_occlusion_level();
	float get_transmission_level();
	float get_distance_attenuation_level();

	void play_stream(const Ref<AudioStream> &p_stream, float p_from_offset, float p_volume_db, float p_pitch_scale);
	// Ends the source and lets its reverb decay. stop() cuts everything immediately, which is
	// what Godot means by stop, but it is rarely what a reverberant sound should do.
	void stop_ringing_out();
	Ref<AudioStream> get_inner_stream();
	Ref<AudioStreamPlayback> get_inner_stream_playback();

	PackedStringArray _get_configuration_warnings() const override;
};

#endif // STEAM_AUDIO_PLAYER_H
