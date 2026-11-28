#ifndef STEAM_AUDIO_STREAM_H
#define STEAM_AUDIO_STREAM_H

#include "godot_cpp/classes/ref.hpp"
#include "player.hpp"
#include <phonon.h>
#include <godot_cpp/classes/audio_frame.hpp>
#include <godot_cpp/classes/audio_stream.hpp>
#include <godot_cpp/classes/audio_stream_playback.hpp>
#include <godot_cpp/templates/safe_refcount.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <unordered_set>
#include <vector>

using namespace godot;

class SteamAudio;

class SteamAudioStream : public AudioStream {
	GDCLASS(SteamAudioStream, AudioStream)
	friend class SteamAudioStreamPlayback;
	Ref<AudioStream> stream;

protected:
	static void _bind_methods();

public:
	SteamAudioStream();
	~SteamAudioStream();

	Ref<AudioStreamPlayback> _instantiate_playback() const override;
	void set_stream(Ref<AudioStream> p_stream);
	Ref<AudioStream> get_stream();

	std::shared_ptr<SteamAudioPlayerLink> link;
};

class SteamAudioStreamPlayback : public AudioStreamPlayback {
	GDCLASS(SteamAudioStreamPlayback, AudioStreamPlayback);
	friend class SteamAudioStream;

private:
	// The audio thread mixes the inner playback while the game thread swaps, stops or releases it.
	// Everything below is touched under this lock; engine objects are made and dropped outside it,
	// since the audio thread holds the driver's lock while it waits here.
	std::mutex mux;
	Ref<AudioStream> stream;
	Ref<AudioStreamPlayback> stream_playback;

	std::atomic<bool> is_active{false};

	// Steam Audio renders exactly frameSize samples per call at its own rate, Godot asks for whatever
	// it likes at the device's. Rendered blocks queue up and are read at a fractional position, with
	// one frame kept before it for the interpolation; at equal rates the read lands on whole frames.
	std::vector<AudioFrame> pending;
	std::vector<AudioFrame> queue;
	double queue_pos = 1.0;
	bool queue_flushed = false;
	void reset_queue();
	bool source_done = false;
	// Once the source runs out, the effects keep ringing for as long as their impulse responses
	// last. Cutting there is what makes a sound stop dead in a cathedral.
	std::atomic<bool> tail_requested{ false };
	bool tail_active = false;
	bool tail_done = false;
	int tail_blocks = 0;
	int tail_drain = 2;
	PackedVector2Array scratch;
	// This block's copy of what tick() last wrote, so the audio thread never reads it mid-update.
	// The tail keeps using the last one.
	IPLDirectEffectParams direct_now{};
	IPLVector3 direction_now{ 0.0f, 0.0f, -1.0f };
	bool path_was_on = false;
	// The path's direction in the listener's space, kept for its tail.
	IPLVector3 path_direction_now{ 0.0f, 0.0f, -1.0f };
	// Simulation results arrive once a tick and some of them jump: an edge crossed, a route found
	// or lost, a reflection slot won or lost. The mix eases toward them, so a jump plays as a short
	// fade instead of a cut. A sound that (re)starts takes them as they are.
	bool eased = false;
	float eased_occlusion = 1.0f;
	float eased_transmission[IPL_NUM_BANDS] = { 1.0f, 1.0f, 1.0f };
	float eased_path_sh[4] = {};
	float eased_path_eq[IPL_NUM_BANDS] = {};
	int eased_path_count = 0;
	float path_gain = 0.0f;
	float refl_gain = 0.0f;
	bool refl_was_on = false;

	void snapshot(LocalSteamAudioState *ls);
	void ease_direct(float ease);
	int32_t mix_dry(AudioFrame *buffer, float rate_scale, int32_t frames);
	int process_block(GlobalSteamAudioState *gs, LocalSteamAudioState *ls, float rate_scale);
	int process_tail_block(GlobalSteamAudioState *gs, LocalSteamAudioState *ls);

protected:
	static void _bind_methods();

public:
	SteamAudioStreamPlayback();
	~SteamAudioStreamPlayback();

	void set_stream(Ref<AudioStream> p_stream);
	Ref<AudioStreamPlayback> get_stream_playback();
	// Drops the inner stream and its playback. Called when the player is being destroyed.
	void release_inner();
	// Stop pulling from the source but keep mixing until the effects have nothing left, so the
	// reverb of a sound that ends rings out instead of being cut with it.
	void begin_tail() { tail_requested.store(true); }

	virtual int32_t _mix(AudioFrame *buffer, float rate_scale, int32_t frames) override;
	int play_stream(const Ref<AudioStream> &p_stream, float p_from_offset,
			float p_volume_db, float p_pitch_scale);
	// Starts the inner stream and clears the block and tail state. Volume and pitch are the
	// player's, not the playback's, which is why play_stream ignores those two arguments.
	void restart(const Ref<AudioStream> &p_stream, float p_from_offset);
	void _start(double from_pos) override;
	void _stop() override;
	bool _is_playing() const override;

	std::shared_ptr<SteamAudioPlayerLink> link;

	// At shutdown Godot frees an extension's classes before the audio server lets go of its
	// playbacks, and the last release of one then reads the freed class. Called from the
	// extension's first deinit, this keeps every live playback referenced past that release.
	// The process reclaims them.
	static void pin_for_shutdown();

private:
	static std::mutex live_mux;
	static std::unordered_set<SteamAudioStreamPlayback *> live;
};

#endif
