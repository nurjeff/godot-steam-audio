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
	static constexpr float kMaxTailSeconds = 8.0f;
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
	// Whether this sound has started pulling from its source, and for how many blocks it has waited
	// for the source's first simulation. Reset with eased whenever a sound starts.
	bool started = false;
	int held_blocks = 0;
	static constexpr float kMaxHoldSeconds = 0.25f;
	// Out of the voice budget the effects are skipped and the source only advances. It fades out
	// over kVoiceOutSeconds and back in over kVoiceInSeconds; coming back, the effects start fresh.
	float voice_gain = 1.0f;
	bool voice_was_virtual = false;
	static constexpr float kVoiceOutSeconds = 0.25f;
	static constexpr float kVoiceInSeconds = 0.05f;
	// The sound's dry mono input since it started, up to kCatchUpSeconds of it. Reverb that arrives
	// after the sound began (its first reflection pass, or a slot won mid-sound) is fed this first,
	// so it rings with what was already played instead of only with what comes next.
	static constexpr float kCatchUpSeconds = 0.4f;
	std::vector<float> history;
	// The last samples of the dry sound and this block, for the reverb's filter.
	std::vector<float> eq_line;
	void equalize_reverb(const std::vector<float> &taps, IPLAudioBuffer &mono);
	int history_blocks = 0;
	int history_next = 0;
	int blocks_played = 0;
	void begin_sound() {
		eased = false;
		started = false;
		held_blocks = 0;
		voice_gain = 1.0f;
		voice_was_virtual = false;
		history_blocks = 0;
		history_next = 0;
		blocks_played = 0;
		eq_line.clear();
	}
	void remember_block(const IPLAudioBuffer &mono, int capacity);
	void catch_up_reverb(GlobalSteamAudioState *gs, LocalSteamAudioState *ls, int capacity,
			IPLReflectionEffect effect, IPLReflectionEffectParams &outputs, IPLAudioBuffer &wet, const float *through);
	float eased_occlusion = 1.0f;
	float eased_transmission[IPL_NUM_BANDS] = { 1.0f, 1.0f, 1.0f };
	float eased_path_sh[4] = {};
	float eased_path_eq[IPL_NUM_BANDS] = {};
	int eased_path_count = 0;
	float path_gain = 0.0f;
	float refl_gain = 0.0f;
	bool refl_was_on = false;
	float refl_send_was = 0.0f;
	// How much the reverb gains by the source being out of sight.
	float hidden_boost = 1.0f;
	// The reverb from beyond a partition: faded like a slot, its EQ eased as the ear moves.
	float leak_gain = 0.0f;
	bool leak_was_on = false;
	float leak_ear_gain = 1.0f;
	float eased_leak_eq[IPL_NUM_BANDS] = {};
	float refl_through_now[IPL_NUM_BANDS] = { 1.0f, 1.0f, 1.0f };
	float eased_refl_through[IPL_NUM_BANDS] = { 1.0f, 1.0f, 1.0f };
	float ear_gain = 1.0f;
	int ear_epoch_now = 0;
	int ear_epoch_seen = 0;
	bool refl_eq_was_on = false;
	void mix_leak(GlobalSteamAudioState *gs, LocalSteamAudioState *ls, IPLReflectionEffectType type, float block_seconds, bool snap, int history_capacity);
	IPLAudioBuffer *reflection_input(LocalSteamAudioState *ls, float block_seconds, bool snap);

	void snapshot(LocalSteamAudioState *ls);
	void ease_direct(float block_seconds, bool snap);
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
