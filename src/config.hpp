#ifndef STEAM_AUDIO_CONFIG_H
#define STEAM_AUDIO_CONFIG_H

#include "godot_cpp/classes/node3d.hpp"
#include "godot_cpp/classes/wrapped.hpp"
#include "phonon.h"
#include "steam_audio.hpp"
#include <godot_cpp/variant/packed_string_array.hpp>
#include <vector>

using namespace godot;

VARIANT_ENUM_CAST(SteamAudio::GodotSteamAudioLogLevel);
VARIANT_ENUM_CAST(IPLSceneType);

class SteamAudioConfig : public Node3D {
	GDCLASS(SteamAudioConfig, Node3D);

private:
	std::vector<IPLStaticMesh> meshes;

	void process_internal(double delta);
	void ready_internal();

protected:
	static void _bind_methods();

public:
	static SteamAudio::GodotSteamAudioLogLevel log_level;
	static float hrtf_volume;
	static IPLHRTFNormType hrtf_normalization;
	static int max_ambisonics_order;
	static int max_num_occ_samples;
	static int max_num_refl_rays;
	static int num_diffuse_samples;
	static float max_refl_duration;
	static int max_num_refl_srcs;
	static int max_num_path_srcs;
	static int max_num_voices;
	static int num_refl_threads;
	static IPLSceneType scene_type;
	static IPLReflectionEffectType reflection_type;
	static int path_vis_samples;

	SteamAudioConfig();
	~SteamAudioConfig();
	void _notification(int p_what);

	PackedStringArray _get_configuration_warnings() const override;

	SteamAudio::GodotSteamAudioLogLevel get_global_log_level();
	void set_global_log_level(SteamAudio::GodotSteamAudioLogLevel p_global_log_level);

	float get_hrtf_volume();
	void set_hrtf_volume(float p_hrtf_volume);
	IPLHRTFNormType get_hrtf_normalization();
	void set_hrtf_normalization(IPLHRTFNormType p_hrtf_normalization);
	int get_max_ambisonics_order();
	void set_max_ambisonics_order(int p_max_ambisonics_order);
	IPLSceneType get_scene_type();
	void set_scene_type(IPLSceneType p_scene_type);
	IPLReflectionEffectType get_reflection_type();
	void set_reflection_type(IPLReflectionEffectType p_reflection_type);
	int get_num_refl_threads();
	void set_num_refl_threads(int p_num_refl_threads);
	int get_max_num_refl_srcs();
	void set_max_num_refl_srcs(int p_max_num_refl_srcs);
	int get_max_num_path_srcs();
	void set_max_num_path_srcs(int p_max_num_path_srcs);
	int get_max_num_voices();
	void set_max_num_voices(int p_max_num_voices);
	float get_max_refl_duration();
	void set_max_refl_duration(float p_max_refl_duration);
	int get_num_diffuse_samples();
	void set_num_diffuse_samples(int p_num_diffuse_samples);
	int get_max_num_refl_rays();
	void set_max_num_refl_rays(int p_max_num_refl_rays);
	int get_max_num_occ_samples();
	void set_max_num_occ_samples(int p_max_num_occ_samples);
	int get_path_vis_samples();
	void set_path_vis_samples(int p_path_vis_samples);
};

#endif // STEAM_AUDIO_CONFIG_H
