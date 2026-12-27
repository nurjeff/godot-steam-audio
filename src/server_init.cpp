#include "server_init.hpp"
#include "config.hpp"
#include "phonon.h"
#include "steam_audio.hpp"
#include <algorithm>
#include <godot_cpp/classes/audio_server.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/os.hpp>

using namespace godot;

IPLAudioSettings create_audio_cfg() {
	// What the device runs at: the project setting is only a request, and WASAPI keeps the device's own
	// rate. HRTFs and reverb built for 44.1 kHz and played at 48 kHz come out 9% short and pitched up.
	int sample_rate = int(AudioServer::get_singleton()->get_mix_rate());
	if (sample_rate <= 0) {
		sample_rate = ProjectSettings::get_singleton()->get_setting("audio/driver/mix_rate");
	}
	// The default HRTF only comes in these two rates, and any other failed the whole init. The
	// playbacks resample to the device instead (96 kHz DACs, 16 kHz Bluetooth headsets).
	if (sample_rate != 44100 && sample_rate != 48000) {
		SteamAudio::log(SteamAudio::log_info,
				vformat("The output device runs at %d Hz; Steam Audio renders at 48000 Hz and is resampled to it.", sample_rate).utf8().get_data());
		sample_rate = 48000;
	}
	int output_latency = ProjectSettings::get_singleton()->get_setting("audio/driver/output_latency");
	int frame_size = Math::closest_power_of_2(uint32_t(output_latency * sample_rate / 1000));
	return IPLAudioSettings{ sample_rate, int(frame_size) };
}

IPLHRTF create_hrtf(IPLContext ctx, IPLAudioSettings audio_cfg) {
	// Zero-initialized: normType and the SOFA fields were being passed uninitialized.
	IPLHRTFSettings hrtf_cfg{};
	hrtf_cfg.type = IPL_HRTFTYPE_DEFAULT;
	hrtf_cfg.volume = SteamAudioConfig::hrtf_volume;
	hrtf_cfg.normType = SteamAudioConfig::hrtf_normalization;

	IPLHRTF hrtf = nullptr;
	IPLerror err = iplHRTFCreate(ctx, &audio_cfg, &hrtf_cfg, &hrtf);
	handleErr(err);
	return hrtf;
}

IPLAmbisonicsDecodeEffect create_ambisonics_decode_effect(IPLContext ctx, IPLAudioSettings audio_cfg, IPLHRTF hrtf) {
	IPLAmbisonicsDecodeEffectSettings ambi_dec_cfg;
	ambi_dec_cfg.maxOrder = SteamAudioConfig::max_ambisonics_order;
	ambi_dec_cfg.hrtf = hrtf;
	IPLSpeakerLayout layout;
	layout.type = IPL_SPEAKERLAYOUTTYPE_STEREO;
	ambi_dec_cfg.speakerLayout = layout;

	IPLAmbisonicsDecodeEffect ambi_dec_effect = nullptr;
	IPLerror err = iplAmbisonicsDecodeEffectCreate(ctx, &audio_cfg,
			&ambi_dec_cfg,
			&ambi_dec_effect);
	handleErr(err);
	return ambi_dec_effect;
}

IPLAmbisonicsEncodeEffect create_ambisonics_encode_effect(IPLContext ctx, IPLAudioSettings audio_cfg) {
	IPLAmbisonicsEncodeEffectSettings ambi_enc_cfg;
	ambi_enc_cfg.maxOrder = SteamAudioConfig::max_ambisonics_order;

	IPLAmbisonicsEncodeEffect ambi_enc_effect = nullptr;
	IPLerror err = iplAmbisonicsEncodeEffectCreate(ctx, &audio_cfg, &ambi_enc_cfg, &ambi_enc_effect);
	handleErr(err);
	return ambi_enc_effect;
}

IPLSimulator create_simulator(IPLContext ctx, IPLAudioSettings audio_cfg, IPLSceneSettings scene_cfg, IPLSimulationFlags flags) {
	IPLSimulationSettings sim_cfg{};
	sim_cfg.flags = flags;
	sim_cfg.sceneType = scene_cfg.type;
	sim_cfg.frameSize = audio_cfg.frameSize;
	sim_cfg.samplingRate = audio_cfg.samplingRate;
	sim_cfg.reflectionType = SteamAudioConfig::reflection_type;
	sim_cfg.maxNumOcclusionSamples = SteamAudioConfig::max_num_occ_samples;
	sim_cfg.maxNumRays = SteamAudioConfig::max_num_refl_rays;
	sim_cfg.numDiffuseSamples = SteamAudioConfig::num_diffuse_samples;
	sim_cfg.maxDuration = SteamAudioConfig::max_refl_duration;
	sim_cfg.maxOrder = SteamAudioConfig::max_ambisonics_order;
	sim_cfg.maxNumSources = SteamAudioConfig::max_num_refl_srcs;
	sim_cfg.numThreads = SteamAudioConfig::num_refl_threads;
	if (sim_cfg.numThreads <= 0) {
		sim_cfg.numThreads = std::clamp(int(OS::get_singleton()->get_processor_count()) / 4, 2, 8);
	}
	sim_cfg.numVisSamples = SteamAudioConfig::path_vis_samples;

	IPLSimulator sim = nullptr;
	IPLerror err = iplSimulatorCreate(ctx, &sim_cfg, &sim);
	handleErr(err);
	return sim;
}

IPLSceneSettings create_scene_cfg(IPLContext ctx) {
	IPLSceneSettings scene_cfg = {};

	if (SteamAudioConfig::scene_type == IPL_SCENETYPE_EMBREE && embree_dev == nullptr &&
			OS::get_singleton()->get_name() == "macOS" &&
			Engine::get_singleton()->get_architecture_name() == "arm64") {
		// Valve's own library has no Embree for Apple Silicon, the one from phonon/build.sh has.
		IPLEmbreeDeviceSettings embree_cfg{};
		if (iplEmbreeDeviceCreate(ctx, &embree_cfg, &embree_dev) != IPL_STATUS_SUCCESS) {
			embree_dev = nullptr;
			SteamAudioConfig::scene_type = IPL_SCENETYPE_DEFAULT;
			SteamAudio::log(SteamAudio::log_info, "This phonon library has no Embree for Apple Silicon, reverting to default scene type.");
		}
	} else if (SteamAudioConfig::scene_type == IPL_SCENETYPE_EMBREE &&
			OS::get_singleton()->get_name() == "Android") {
		SteamAudioConfig::scene_type = IPL_SCENETYPE_DEFAULT;
		SteamAudio::log(SteamAudio::log_info, "Embree is not supported on Android, reverting to default scene type.");
	} else if (SteamAudioConfig::scene_type == IPL_SCENETYPE_EMBREE &&
			OS::get_singleton()->get_name() == "iOS") {
		SteamAudioConfig::scene_type = IPL_SCENETYPE_DEFAULT;
		SteamAudio::log(SteamAudio::log_info, "Embree is not supported on iOS, reverting to default scene type.");
	}

	scene_cfg.type = SteamAudioConfig::scene_type;
	if (scene_cfg.type == IPL_SCENETYPE_EMBREE) {
		IPLEmbreeDeviceSettings embree_cfg{};
		if (embree_dev == nullptr) {
			IPLerror err = iplEmbreeDeviceCreate(ctx, &embree_cfg, &embree_dev);
			handleErr(err);
		}
		scene_cfg.embreeDevice = embree_dev;
	}
	return scene_cfg;
}

IPLContext create_ctx() {
	IPLContextSettings ctx_cfg{};
	ctx_cfg.version = STEAMAUDIO_VERSION;
	ctx_cfg.logCallback = log_callback;
	// Left at its default, Steam Audio mixes with SSE2 only. This is an upper limit, lowered to what the CPU has.
	ctx_cfg.simdLevel = IPL_SIMDLEVEL_AVX2;
	IPLContext ctx = nullptr;
	IPLerror err = iplContextCreate(&ctx_cfg, &ctx);
	handleErr(err);
	return ctx;
}
