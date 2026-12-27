#include "stream.hpp"
#include "config.hpp"
#include "godot_cpp/classes/audio_server.hpp"
#include "godot_cpp/classes/engine.hpp"
#include "godot_cpp/core/class_db.hpp"
#include "godot_cpp/variant/packed_vector2_array.hpp"
#include "server.hpp"
#include "steam_audio.hpp"
#include <phonon.h>
#include <godot_cpp/core/object.hpp>
#include <godot_cpp/core/property_info.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>

SteamAudioStream::SteamAudioStream() {}
SteamAudioStream::~SteamAudioStream() {}

void SteamAudioStream::_bind_methods() {}

Ref<AudioStreamPlayback> SteamAudioStream::_instantiate_playback() const {
	Ref<SteamAudioStreamPlayback> playback;
	playback.instantiate();
	playback->set_stream(stream);
	playback->link = link;

	return playback;
}

void SteamAudioStream::set_stream(Ref<AudioStream> p_stream) { stream = p_stream; }
Ref<AudioStream> SteamAudioStream::get_stream() { return this->stream; }

// ----------------------------------------------------
// SteamAudioStreamPlayback

std::mutex SteamAudioStreamPlayback::live_mux;
std::unordered_set<SteamAudioStreamPlayback *> SteamAudioStreamPlayback::live;

SteamAudioStreamPlayback::SteamAudioStreamPlayback() {
	reset_queue();
	std::lock_guard<std::mutex> lock(live_mux);
	live.insert(this);
}

SteamAudioStreamPlayback::~SteamAudioStreamPlayback() {
	std::lock_guard<std::mutex> lock(live_mux);
	live.erase(this);
}

void SteamAudioStreamPlayback::pin_for_shutdown() {
	std::lock_guard<std::mutex> lock(live_mux);
	for (SteamAudioStreamPlayback *playback : live) {
		// Two, because Godot already consults the class when a release leaves one reference.
		playback->reference();
		playback->reference();
	}
}

static void fill_silence(AudioFrame *buffer, int32_t from, int32_t to) {
	for (int32_t i = from; i < to; i++) {
		buffer[i].left = 0.0f;
		buffer[i].right = 0.0f;
	}
}

static AudioFrame silent_frame() {
	AudioFrame frame;
	frame.left = 0.0f;
	frame.right = 0.0f;
	return frame;
}

// Four-point Hermite, as Godot's own resampler; t == 0 gives y1 exactly.
static float hermite(float y0, float y1, float y2, float y3, float t) {
	const float c1 = 0.5f * (y2 - y0);
	const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
	const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
	return ((c3 * t + c2) * t + c1) * t + y1;
}

void SteamAudioStreamPlayback::reset_queue() {
	queue.assign(1, silent_frame());
	queue_pos = 1.0;
	queue_flushed = false;
}

// Baked reverb is the response of the room the listener is standing in, looked up at the
// listener's probes. It carries nothing about where the source is, so on its own a source on the
// far side of a closed door arrives at full strength, louder than it would be in the same room.
// Send it in at the gain its direct path would have had, which is what a reverb send is.
static float baked_reverb_send(const LocalSteamAudioState *ls, const IPLDirectEffectParams &direct) {
	float send = 1.0f;
	if (ls->cfg.is_dist_attn_on) {
		send *= direct.distanceAttenuation;
	}
	if (ls->cfg.is_occlusion_on) {
		float through = (direct.transmission[0] + direct.transmission[1] + direct.transmission[2]) / 3.0f;
		send *= direct.occlusion + (1.0f - direct.occlusion) * through;
	}
	return std::clamp(send, 0.0f, 1.0f);
}

// The path's SH coefficients already fall off with the length of the route (path_simulator.cpp:
// weight / max(length, 1), with the virtual source placed that far away), so distance is not
// applied again here. With the source in sight the simulator returns the direct line itself as a
// path, a second copy of the direct sound; weighted by how occluded the source is, the path takes
// over as the direct sound fades instead of doubling it.
static float path_send(const LocalSteamAudioState *ls, const IPLDirectEffectParams &direct) {
	return ls->cfg.is_occlusion_on ? std::clamp(1.0f - direct.occlusion, 0.0f, 1.0f) : 1.0f;
}

// Baked reverb is sent at the direct path's gain; simulated reflections already carry their
// own. Both are then scaled by the player's mix, which is a taste setting, not physics.
static float reflection_send(const LocalSteamAudioState *ls, const IPLDirectEffectParams &direct) {
	return (ls->cfg.is_baked_reverb_on ? baked_reverb_send(ls, direct) : 1.0f) * ls->cfg.reflection_mix;
}

// reflection_mix is for a source in view. Behind something it moves to hidden_reflection_mix; what
// comes through walls, as from a source shut in, keeps the first.
static float hidden_boost_for(const LocalSteamAudioState *ls, const IPLDirectEffectParams &direct, const float *through) {
	const float mix = ls->cfg.reflection_mix;
	if (!ls->cfg.is_occlusion_on || mix <= 0.0f || mix >= ls->cfg.hidden_reflection_mix ||
			*std::min_element(through, through + IPL_NUM_BANDS) < 0.999f) {
		return 1.0f;
	}
	const float hidden = std::clamp(1.0f - direct.occlusion, 0.0f, 1.0f);
	return 1.0f + (ls->cfg.hidden_reflection_mix / mix - 1.0f) * hidden;
}

static IPLCoordinateSpace3 listener_now(GlobalSteamAudioState *gs) {
	std::lock_guard<std::mutex> lock(gs->listener_mux);
	return gs->listener_coords;
}

static void leak_eq_now(GlobalSteamAudioState *gs, float *eq) {
	std::lock_guard<std::mutex> lock(gs->listener_mux);
	std::copy(gs->leak_eq, gs->leak_eq + IPL_NUM_BANDS, eq);
}

static void scale_buffer(IPLAudioBuffer &buffer, float gain) {
	for (int i = 0; i < buffer.numChannels; i++) {
		for (int j = 0; j < buffer.numSamples; j++) {
			buffer.data[i][j] *= gain;
		}
	}
}

// A gain that changes from block to block glides through the block; held for its length it steps at
// every edge, a crackle under anything steady.
static void ramp_buffer(IPLAudioBuffer &buffer, float from, float to) {
	if (from == 1.0f && to == 1.0f) {
		return;
	}
	for (int i = 0; i < buffer.numChannels; i++) {
		for (int j = 0; j < buffer.numSamples; j++) {
			buffer.data[i][j] *= from + (to - from) * float(j + 1) / float(buffer.numSamples);
		}
	}
}

static IPLVector3 unit_or_ahead(IPLVector3 v) {
	const float length = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
	// Also catches NaN: a source at the listener has no direction to speak of.
	if (!(length > 1e-6f)) {
		return IPLVector3{ 0.0f, 0.0f, -1.0f };
	}
	return IPLVector3{ v.x / length, v.y / length, v.z / length };
}

// Writes the direct path into bufs.out. It goes through the HRTF as a point, as Steam Audio's own
// engine plugins render it: encoding it to first-order ambisonics and decoding that binaurally took
// 6 to 15 dB off everything above 1 kHz.
static void render_direct(GlobalSteamAudioState *gs, LocalSteamAudioState *ls, IPLVector3 direction) {
	if (!ls->cfg.is_ambisonics_on) {
		for (int i = 0; i < ls->bufs.out.numChannels; i++) {
			for (int j = 0; j < ls->bufs.out.numSamples; j++) {
				ls->bufs.out.data[i][j] = ls->bufs.direct.data[i][j];
			}
		}
		return;
	}
	iplAudioBufferDownmix(gs->ctx, &ls->bufs.direct, &ls->bufs.mono);
	IPLBinauralEffectParams params{};
	params.direction = unit_or_ahead(direction);
	params.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
	params.spatialBlend = 1.0f;
	params.hrtf = gs->hrtf;
	iplBinauralEffectApply(ls->fx.binaural, &params, &ls->bufs.mono, &ls->bufs.out);
}

// Writes the paths into bufs.path_out as one point source: their summed gain and EQ through the
// mono direct effect, then the HRTF from the direction they arrive from. Steam Audio's SH
// (sh.cpp: Google's basis without the Condon-Shortley phase, axes converted from its own) put
// 0.2821 * gain in the first coefficient and 0.4886 * gain * (-x, y, -z) of the world-space
// arrival direction in the next three. Returns that direction in the listener's space.
static IPLVector3 render_path(GlobalSteamAudioState *gs, LocalSteamAudioState *ls, const float *sh, int count,
		const float *eq, float send, const IPLCoordinateSpace3 &listener, IPLVector3 fallback) {
	IPLDirectEffectParams params{};
	params.flags = static_cast<IPLDirectEffectFlags>(IPL_DIRECTEFFECTFLAGS_APPLYDISTANCEATTENUATION |
			IPL_DIRECTEFFECTFLAGS_APPLYOCCLUSION | IPL_DIRECTEFFECTFLAGS_APPLYTRANSMISSION);
	params.transmissionType = IPL_TRANSMISSIONTYPE_FREQDEPENDENT;
	params.occlusion = 0.0f;
	params.distanceAttenuation = std::max(sh[0], 0.0f) / 0.28209479f * send;
	// What bending around the route's corners costs per band (UTD, deviation.cpp), overall loss
	// included. Normalized to its loudest band, as the path effect's normalizeEQ did, a source around
	// a corner came through as clear as one in the open and drowned out its muffled direct sound.
	for (int i = 0; i < IPL_NUM_BANDS; i++) {
		params.transmission[i] = std::clamp(eq[i], 0.0f, 1.0f);
	}
	iplDirectEffectApply(ls->fx.path_eq, &params, &ls->bufs.mono, &ls->bufs.path_mono);

	IPLVector3 direction = fallback;
	if (count >= 4) {
		const IPLVector3 world{ -sh[1], sh[2], -sh[3] };
		const float length = std::sqrt(world.x * world.x + world.y * world.y + world.z * world.z);
		if (length > 1e-6f) {
			const IPLVector3 toward{ listener.origin.x + world.x / length, listener.origin.y + world.y / length,
				listener.origin.z + world.z / length };
			direction = iplCalculateRelativeDirection(gs->ctx, toward, listener.origin, listener.ahead, listener.up);
		}
	}
	IPLBinauralEffectParams binaural{};
	binaural.direction = unit_or_ahead(direction);
	binaural.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
	binaural.spatialBlend = 1.0f;
	binaural.hrtf = gs->hrtf;
	iplBinauralEffectApply(ls->fx.path_binaural, &binaural, &ls->bufs.path_mono, &ls->bufs.path_out);
	return direction;
}

int32_t SteamAudioStreamPlayback::_mix(AudioFrame *buffer, float rate_scale, int32_t frames) {
	if (link == nullptr || Engine::get_singleton()->is_editor_hint()) {
		fill_silence(buffer, 0, frames);
		return frames;
	}

	auto gs = SteamAudioServer::get_singleton()->get_global_state(false);
	if (gs == nullptr) {
		if (SteamAudioServer::get_singleton()->is_unavailable()) {
			return mix_dry(buffer, rate_scale, frames);
		}
		fill_silence(buffer, 0, frames);
		return frames;
	}

	struct MixTimer {
		std::chrono::steady_clock::time_point from = std::chrono::steady_clock::now();
		~MixTimer() {
			SteamAudioServer::get_singleton()->note_mix_ns(uint64_t(
					std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count()));
		}
	} mix_timer;

	std::lock_guard<std::mutex> inner_lock(mux);
	if (stream_playback.is_null()) {
		fill_silence(buffer, 0, frames);
		return frames;
	}
	// The player's destructor takes this one, so either it is gone or it stays until this block is out.
	std::lock_guard<std::mutex> lock(link->mux);
	LocalSteamAudioState *ls = link->player == nullptr ? nullptr : link->player->get_local_state();
	if (ls == nullptr || !ls->src.player) {
		fill_silence(buffer, 0, frames);
		return frames;
	}

	// Read live: Windows can move the game to another device, and another rate, mid-session.
	const double device_rate = AudioServer::get_singleton()->get_mix_rate();
	const double render_rate = gs->audio_cfg.samplingRate;
	const double step = device_rate > 0.0 ? render_rate / device_rate : 1.0;
	// Inner playbacks resample to the device rate on their own, so they are asked for Steam Audio's.
	const float inner_scale = float(rate_scale / step);

	int32_t written = 0;
	while (written < frames) {
		const int i = int(queue_pos);
		if (i + 2 >= int(queue.size())) {
			if (queue_flushed) {
				break;
			}
			const int got = process_block(gs, ls, inner_scale);
			if (got > 0) {
				queue.insert(queue.end(), pending.begin(), pending.begin() + got);
			} else {
				// Two silent frames to interpolate the last real ones out against.
				queue.resize(queue.size() + 2, silent_frame());
				queue_flushed = true;
			}
			continue;
		}
		const float t = float(queue_pos - i);
		buffer[written].left = hermite(queue[i - 1].left, queue[i].left, queue[i + 1].left, queue[i + 2].left, t);
		buffer[written].right = hermite(queue[i - 1].right, queue[i].right, queue[i + 1].right, queue[i + 2].right, t);
		written++;
		queue_pos += step;
	}
	// Downsampling can step past the end; only what exists is dropped, so the position still
	// counts from the first frame kept.
	const int consumed = std::min(int(queue_pos) - 1, int(queue.size()));
	if (consumed > 0) {
		queue.erase(queue.begin(), queue.begin() + consumed);
		queue_pos -= consumed;
	}

	fill_silence(buffer, written, frames);
	return written > 0 ? written : 0;
}

// Steam Audio failed to start on this machine: the source plays as it is, and the player has
// handed panning and distance back to Godot.
int32_t SteamAudioStreamPlayback::mix_dry(AudioFrame *buffer, float rate_scale, int32_t frames) {
	std::lock_guard<std::mutex> lock(mux);
	if (stream_playback.is_null() || tail_requested.load()) {
		fill_silence(buffer, 0, frames);
		return stream_playback.is_null() ? frames : 0;
	}
	scratch = stream_playback->mix_audio(rate_scale, frames);
	const int got = std::min(int(scratch.size()), int(frames));
	const Vector2 *src = scratch.ptr();
	for (int i = 0; i < got; i++) {
		buffer[i].left = src[i].x;
		buffer[i].right = src[i].y;
	}
	fill_silence(buffer, got, frames);
	return got;
}

void SteamAudioStreamPlayback::snapshot(LocalSteamAudioState *ls) {
	// Before the lock: the server bumps the epoch after the walls it goes with.
	ear_epoch_now = ls->ear_epoch_mix.load();
	std::lock_guard<std::mutex> lock(ls->direct_mux);
	direct_now = ls->direct_outputs;
	direction_now = ls->hrtf_direction;
	std::copy(ls->refl_through, ls->refl_through + IPL_NUM_BANDS, refl_through_now);
}

// How fast the mix follows the simulation (see eased in the header). Steam Audio eases the
// direct effect's overall gain over a few blocks on its own, but swaps its EQ within one, so a
// source going behind a wall changed its colour at once.
constexpr float kOcclusionEaseSeconds = 0.06f;
// What the walls let through is judged along one line, and jumps by tens of decibels where that line
// crosses one wall more or less, while the ear hears all of the source. Eased in decibels.
constexpr float kTransmissionEaseSeconds = 0.25f;
constexpr float kLeastTransmission = 1e-5f;
constexpr float kPathEaseSeconds = 0.08f;
constexpr float kPathFadeSeconds = 0.15f;
constexpr float kReflectionFadeSeconds = 0.25f;
constexpr float kHiddenEaseSeconds = 0.25f;
constexpr float kLeakEaseSeconds = 0.15f;
// The server waits a little longer than the fade out before it moves a shut-in source's reverb.
constexpr float kEarFadeOutSeconds = 0.25f;
constexpr float kEarFadeInSeconds = 0.5f;

static float ease_factor(float block_seconds, float seconds) {
	return 1.0f - std::exp(-block_seconds / seconds);
}

static float step_toward(float value, float target, float step) {
	return value < target ? std::min(target, value + step) : std::max(target, value - step);
}

void SteamAudioStreamPlayback::ease_direct(float block_seconds, bool snap) {
	// In view nothing is heard through walls yet: what a door just shut lets through counts at once.
	const bool in_view = eased_occlusion > 0.9f;
	eased_occlusion += (snap ? 1.0f : ease_factor(block_seconds, kOcclusionEaseSeconds)) * (direct_now.occlusion - eased_occlusion);
	direct_now.occlusion = eased_occlusion;
	const float ease = snap || in_view ? 1.0f : ease_factor(block_seconds, kTransmissionEaseSeconds);
	for (int i = 0; i < IPL_NUM_BANDS; i++) {
		const float from = std::log(std::max(eased_transmission[i], kLeastTransmission));
		const float to = std::log(std::max(direct_now.transmission[i], kLeastTransmission));
		eased_transmission[i] = std::exp(from + ease * (to - from));
		direct_now.transmission[i] = eased_transmission[i];
	}
}

// The dry sound as the reverb is fed it, in place; see reverb_eq.hpp.
void SteamAudioStreamPlayback::equalize_reverb(const std::vector<float> &taps, IPLAudioBuffer &mono) {
	const size_t before = taps.empty() ? 0 : taps.size() - 1;
	const size_t block = size_t(mono.numSamples);
	if (eq_line.size() != before + block) {
		eq_line.assign(before + block, 0.0f);
	}
	std::copy(mono.data[0], mono.data[0] + block, eq_line.begin() + before);
	std::fill(mono.data[0], mono.data[0] + block, 0.0f);
	for (size_t t = 0; t < taps.size(); t++) {
		const float tap = taps[t];
		const float *from = eq_line.data() + before - t;
		float *to = mono.data[0];
		for (size_t i = 0; i < block; i++) {
			to[i] += tap * from[i];
		}
	}
	std::copy(eq_line.end() - before, eq_line.end(), eq_line.begin());
}

void SteamAudioStreamPlayback::remember_block(const IPLAudioBuffer &mono, int capacity) {
	const int block = mono.numSamples;
	if (int(history.size()) < capacity * block) {
		history.assign(size_t(capacity * block), 0.0f);
		history_blocks = 0;
		history_next = 0;
	}
	std::copy(mono.data[0], mono.data[0] + block, history.begin() + size_t(history_next * block));
	history_next = (history_next + 1) % capacity;
	history_blocks = std::min(history_blocks + 1, capacity);
}

// Whether a catch-up fits this callback: each convolves up to kCatchUpSeconds of sound at once, and
// several in one callback could make it late. The others wait a block, 10 ms.
static bool may_catch_up(GlobalSteamAudioState *gs) {
	const auto now = std::chrono::steady_clock::now();
	if (now - gs->last_catch_up < std::chrono::milliseconds(5)) {
		return false;
	}
	gs->last_catch_up = now;
	return true;
}

// Under refl_ir_lock, with the effect just reset: runs the remembered blocks through it, oldest
// first, and throws the output away. What it keeps ringing with is then the reverb of the sound so
// far. The current block follows as usual.
void SteamAudioStreamPlayback::catch_up_reverb(GlobalSteamAudioState *gs, LocalSteamAudioState *ls, int capacity,
		IPLReflectionEffect effect, IPLReflectionEffectParams &outputs, IPLAudioBuffer &wet, const float *through) {
	if (history_blocks == 0 || capacity <= 0) {
		return;
	}
	const int block = gs->audio_cfg.frameSize;
	int index = (history_next - history_blocks + capacity) % capacity;
	const float gain = (through[0] + through[1] + through[2]) / 3.0f;
	for (int n = 0; n < history_blocks; n++) {
		const float *from = history.data() + size_t(index * block);
		for (int i = 0; i < block; i++) {
			ls->bufs.path_mono.data[0][i] = from[i] * gain;
		}
		iplReflectionEffectApply(effect, &outputs, &ls->bufs.path_mono, &wet, nullptr);
		index = (index + 1) % capacity;
	}
}

// Runs one fixed-size Steam Audio block. Returns how many frames of it are valid.
int SteamAudioStreamPlayback::process_block(GlobalSteamAudioState *gs, LocalSteamAudioState *ls, float rate_scale) {
	if (tail_requested.load()) {
		source_done = true;
	}
	if (source_done) {
		return process_tail_block(gs, ls);
	}

	const int block = gs->audio_cfg.frameSize;
	if (int(pending.size()) < block) {
		pending.resize(block);
	}

	// Until the source has been simulated where it plays now, Steam Audio would render it at full
	// volume and in plain view. The sound waits for that, a tick at most, rather than lose its start.
	if (!started) {
		const int max_hold_blocks = int(std::ceil(kMaxHoldSeconds * float(gs->audio_cfg.samplingRate) / float(block)));
		if (!ls->direct_fresh.load() && held_blocks < max_hold_blocks) {
			held_blocks++;
			for (int i = 0; i < block; i++) {
				pending[i] = silent_frame();
			}
			return block;
		}
		started = true;
	}

	scratch = stream_playback->mix_audio(rate_scale, block);
	int available = std::min(int(scratch.size()), block);
	if (available <= 0) {
		source_done = true;
		return process_tail_block(gs, ls);
	}
	if (available < block) {
		source_done = true;
	}

	const Vector2 *src = scratch.ptr();
	for (int i = 0; i < available; i++) {
		ls->bufs.in.data[0][i] = src[i].x;
		ls->bufs.in.data[1][i] = src[i].y;
	}
	// The effects always consume a full block; never let them see the previous one's tail.
	for (int i = available; i < block; i++) {
		ls->bufs.in.data[0][i] = 0.0f;
		ls->bufs.in.data[1][i] = 0.0f;
	}

	const float block_seconds = float(block) / float(gs->audio_cfg.samplingRate);
	const bool want_virtual = ls->voice_virtual.load();
	const float voice_from = voice_gain;
	voice_gain = step_toward(voice_gain, want_virtual ? 0.0f : 1.0f, block_seconds / (want_virtual ? kVoiceOutSeconds : kVoiceInSeconds));
	if (want_virtual && voice_from <= 0.0f) {
		voice_was_virtual = true;
		for (int i = 0; i < block; i++) {
			pending[i] = silent_frame();
		}
		return block;
	}
	const int history_capacity = ls->cfg.is_reflection_on ? int(std::ceil(kCatchUpSeconds / block_seconds)) : 0;
	if (voice_was_virtual) {
		// What the effects hold is from before the pause.
		voice_was_virtual = false;
		history_blocks = 0;
		blocks_played = history_capacity + 1;
		iplDirectEffectReset(ls->fx.direct);
		iplBinauralEffectReset(ls->fx.binaural);
		path_was_on = false;
		refl_was_on = false;
		leak_was_on = false;
		refl_eq_was_on = false;
		eased = false;
	}

	snapshot(ls);
	const bool snap = !eased;
	eased = true;
	ease_direct(block_seconds, snap);
	if (ls->cfg.is_air_absorp_on) {
		direct_now.flags = static_cast<IPLDirectEffectFlags>(
				direct_now.flags |
				IPL_DIRECTEFFECTFLAGS_APPLYAIRABSORPTION);
	}

	if (ls->cfg.is_dist_attn_on) {
		direct_now.flags = static_cast<IPLDirectEffectFlags>(
				direct_now.flags |
				IPL_DIRECTEFFECTFLAGS_APPLYDISTANCEATTENUATION);
	}
	if (ls->cfg.is_occlusion_on) {
		direct_now.flags = static_cast<IPLDirectEffectFlags>(
				direct_now.flags |
				IPL_DIRECTEFFECTFLAGS_APPLYOCCLUSION |
				IPL_DIRECTEFFECTFLAGS_APPLYTRANSMISSION);
		direct_now.transmissionType = ls->cfg.transmission_type;
	}
	if (ls->cfg.is_directivity_on) {
		direct_now.flags = static_cast<IPLDirectEffectFlags>(
				direct_now.flags |
				IPL_DIRECTEFFECTFLAGS_APPLYDIRECTIVITY);
	}

	if (direct_now.flags != 0) {
		iplDirectEffectApply(
				ls->fx.direct, &direct_now,
				&ls->bufs.in, &ls->bufs.direct);
	} else {
		for (int i = 0; i < ls->bufs.direct.numChannels; i++) {
			for (int j = 0; j < ls->bufs.direct.numSamples; j++) {
				ls->bufs.direct.data[i][j] = 0.0f;
			}
		}

		iplAudioBufferMix(gs->ctx, &ls->bufs.in, &ls->bufs.direct);
	}
	// Only the direct path; reflections and paths are fed from the dry input.
	scale_buffer(ls->bufs.direct, ls->cfg.direct_mix);
	render_direct(gs, ls, direction_now);

	IPLAmbisonicsDecodeEffectParams dec_params{};
	dec_params.orientation = listener_now(gs);
	dec_params.order = ls->cfg.ambisonics_order;
	dec_params.hrtf = gs->hrtf;
	dec_params.binaural = IPL_TRUE;

	// A route that goes, or a reflection slot that goes, fades out on what it last had; one that
	// comes fades in.
	const bool route = ls->cfg.is_pathing_on && ls->path_active.load();
	const bool slot = ls->cfg.is_reflection_on && ls->refl_in_range.load();
	if (snap) {
		path_gain = route ? 1.0f : 0.0f;
		refl_gain = slot ? 1.0f : 0.0f;
	}
	path_gain = step_toward(path_gain, route ? 1.0f : 0.0f, block_seconds / kPathFadeSeconds);
	const float refl_gain_from = refl_gain;
	refl_gain = step_toward(refl_gain, slot ? 1.0f : 0.0f, block_seconds / kReflectionFadeSeconds);
	// In plain view the route is the direct sound itself, and there is nothing to add.
	const bool wants_paths = ls->cfg.is_pathing_on && path_gain > 0.0f && path_send(ls, direct_now) > 1e-3f;
	const bool wants_refl = ls->cfg.is_reflection_on && refl_gain > 0.0f;
	if (wants_paths || ls->cfg.is_reflection_on) {
		iplAudioBufferDownmix(gs->ctx, &ls->bufs.in, &ls->bufs.mono);
	}

	if (wants_paths && !path_was_on) {
		// Whatever they last interpolated toward is from the last time a route existed.
		iplDirectEffectReset(ls->fx.path_eq);
		iplBinauralEffectReset(ls->fx.path_binaural);
	}
	if (route) {
		// Copied off the shared vector so the game thread can keep writing into it.
		float sh[4] = {};
		float eq[IPL_NUM_BANDS] = {};
		int count = 0;
		{
			std::lock_guard<std::mutex> lock(ls->path_mux);
			for (int i = 0; i < IPL_NUM_BANDS; i++) {
				eq[i] = ls->path_outputs.eqCoeffs[i];
			}
			count = std::min(int(ls->path_sh.size()), 4);
			for (int i = 0; i < count; i++) {
				sh[i] = ls->path_sh[i];
			}
		}
		// A route switch (another probe nearest, another way round) moves the paths' level,
		// direction and colour at once.
		const float ease = path_was_on ? ease_factor(block_seconds, kPathEaseSeconds) : 1.0f;
		for (int i = 0; i < 4; i++) {
			eased_path_sh[i] += ease * (sh[i] - eased_path_sh[i]);
		}
		for (int i = 0; i < IPL_NUM_BANDS; i++) {
			eased_path_eq[i] += ease * (eq[i] - eased_path_eq[i]);
		}
		eased_path_count = count;
	}
	path_was_on = wants_paths;
	if (wants_paths) {
		path_direction_now = render_path(gs, ls, eased_path_sh, eased_path_count, eased_path_eq,
				path_send(ls, direct_now) * path_gain, dec_params.orientation, direction_now);
		iplAudioBufferMix(gs->ctx, &ls->bufs.path_out, &ls->bufs.out);
	}

	gs->refl_ir_lock.lock();
	// The server makes and drops the effect, and picks its type, under this lock. Parametric reverb
	// carries decay times rather than an impulse response.
	const IPLReflectionEffectType refl_type = ls->refl_fx_type;
	const bool needs_ir = refl_type != IPL_REFLECTIONEFFECTTYPE_PARAMETRIC;
	const bool have_ir = ls->refl_outputs.ir != nullptr && ls->refl_outputs.irSize > 0 && ls->refl_outputs.numChannels > 0;
	// Parametric reverb is made from decay times alone and has a level of its own.
	if (ls->cfg.is_reflection_on && needs_ir) {
		equalize_reverb(gs->reverb_eq, ls->bufs.mono);
	}
	const bool can_refl = wants_refl && ls->fx.refl != nullptr && (!needs_ir || have_ir);
	const bool ear_mute = ls->ear_mute.load();
	if (snap) {
		ear_gain = ear_mute ? 0.0f : 1.0f;
	}
	const float ear_gain_from = ear_gain;
	ear_gain = step_toward(ear_gain, ear_mute ? 0.0f : 1.0f, block_seconds / (ear_mute ? kEarFadeOutSeconds : kEarFadeInSeconds));
	if (ear_epoch_now != ear_epoch_seen && (ear_gain <= 0.0f || !ear_mute)) {
		// The reverb moved between a shut-in source and its ear: what the convolution holds was fed
		// through the other place's walls.
		std::copy(refl_through_now, refl_through_now + IPL_NUM_BANDS, eased_refl_through);
		// Starts over below, with the sound so far.
		refl_was_on = false;
		ear_epoch_seen = ear_epoch_now;
	}
	const bool render_refl = can_refl && (refl_was_on || history_blocks == 0 || may_catch_up(gs));
	if (render_refl && !refl_was_on) {
		// What the convolution still holds is from the last time this source had a slot.
		iplReflectionEffectReset(ls->fx.refl);
		ls->refl_outputs.type = refl_type;
		if (!needs_ir) {
			ls->refl_outputs.numChannels = ambisonic_channels_from(ls->cfg.ambisonics_order);
			ls->refl_outputs.irSize = int(SteamAudioConfig::max_refl_duration * float(gs->audio_cfg.samplingRate));
		}
		catch_up_reverb(gs, ls, history_capacity, ls->fx.refl, ls->refl_outputs, ls->bufs.refl_ambi, eased_refl_through);
		// Fed the whole sound so far: it has its full reverb now, nothing to fade in.
		if (blocks_played <= history_capacity) {
			refl_gain = 1.0f;
		}
	}
	const bool first_refl = render_refl && !refl_was_on;
	refl_was_on = render_refl;
	if (!render_refl) {
		leak_was_on = false;
		leak_gain = 0.0f;
	}
	if (render_refl) {
		// numChannels and irSize describe the impulse response the simulator actually produced,
		// from the listener's reflection order and duration. Substituting the source's own
		// settings here convolved past the end of it whenever the two disagreed.
		ls->refl_outputs.type = refl_type;
		if (!needs_ir) {
			// Parametric reverb is synthesised from decay times, so the simulator reports no
			// impulse response dimensions and the effect needs to be told what to render into.
			ls->refl_outputs.numChannels = ambisonic_channels_from(ls->cfg.ambisonics_order);
			ls->refl_outputs.irSize = int(SteamAudioConfig::max_refl_duration * float(gs->audio_cfg.samplingRate));
		}
		iplReflectionEffectApply(ls->fx.refl, &ls->refl_outputs, reflection_input(ls, block_seconds, snap), &ls->bufs.refl_ambi, nullptr);
		const float boost_from = hidden_boost;
		hidden_boost += (first_refl || snap ? 1.0f : ease_factor(block_seconds, kHiddenEaseSeconds)) *
				(hidden_boost_for(ls, direct_now, refl_through_now) - hidden_boost);
		ramp_buffer(ls->bufs.refl_ambi, ear_gain_from * (first_refl ? hidden_boost : boost_from), ear_gain * hidden_boost);
		mix_leak(gs, ls, refl_type, block_seconds, snap, history_capacity);

		IPLAmbisonicsDecodeEffectParams refl_dec_params = dec_params;
		if (needs_ir) {
			refl_dec_params.order = ambisonic_order_from(ls->refl_outputs.numChannels);
		}
		ls->last_refl_order = refl_dec_params.order;
		iplAmbisonicsDecodeEffectApply(
				ls->fx.refl_dec, &refl_dec_params,
				&ls->bufs.refl_ambi, &ls->bufs.refl_out);
		const float send = reflection_send(ls, direct_now);
		ramp_buffer(ls->bufs.refl_out, (first_refl ? send : refl_send_was) * refl_gain_from, send * refl_gain);
		refl_send_was = send;
		iplAudioBufferMix(gs->ctx, &ls->bufs.refl_out, &ls->bufs.out);
	}
	gs->refl_ir_lock.unlock();
	if (history_capacity > 0) {
		remember_block(ls->bufs.mono, history_capacity);
	}
	blocks_played++;

	const bool ramp = voice_from < 1.0f || voice_gain < 1.0f;
	for (int i = 0; i < block; i++) {
		const float gain = ramp ? voice_from + (voice_gain - voice_from) * float(i + 1) / float(block) : 1.0f;
		pending[i].left = ls->bufs.out.data[0][i] * gain;
		pending[i].right = ls->bufs.out.data[1][i] * gain;
	}
	return block;
}

// What the reflections are fed: the dry input, or for a source shut in, that through its walls.
// path_mono is free by now (the paths are mixed, the catch-up done).
IPLAudioBuffer *SteamAudioStreamPlayback::reflection_input(LocalSteamAudioState *ls, float block_seconds, bool snap) {
	const float ease = snap ? 1.0f : ease_factor(block_seconds, kLeakEaseSeconds);
	bool shaped = false;
	for (int i = 0; i < IPL_NUM_BANDS; i++) {
		eased_refl_through[i] += ease * (refl_through_now[i] - eased_refl_through[i]);
		shaped = shaped || eased_refl_through[i] < 0.999f;
	}
	if (!shaped || ls->fx.refl_eq == nullptr) {
		if (refl_eq_was_on && ls->fx.refl_eq != nullptr) {
			iplDirectEffectReset(ls->fx.refl_eq);
		}
		refl_eq_was_on = false;
		return &ls->bufs.mono;
	}
	refl_eq_was_on = true;
	IPLDirectEffectParams params{};
	params.flags = static_cast<IPLDirectEffectFlags>(IPL_DIRECTEFFECTFLAGS_APPLYOCCLUSION | IPL_DIRECTEFFECTFLAGS_APPLYTRANSMISSION);
	params.transmissionType = IPL_TRANSMISSIONTYPE_FREQDEPENDENT;
	params.occlusion = 0.0f;
	for (int i = 0; i < IPL_NUM_BANDS; i++) {
		params.transmission[i] = std::clamp(eased_refl_through[i], 0.0f, 1.0f);
	}
	iplDirectEffectApply(ls->fx.refl_eq, &params, &ls->bufs.mono, &ls->bufs.path_mono);
	return &ls->bufs.path_mono;
}

// Under refl_ir_lock, after the reflections went into refl_ambi: adds what reaches the ear beyond
// the partition, through the partition's EQ, so it is decoded and sent with them.
void SteamAudioStreamPlayback::mix_leak(GlobalSteamAudioState *gs, LocalSteamAudioState *ls, IPLReflectionEffectType type,
		float block_seconds, bool snap, int history_capacity) {
	const bool needs_ir = type != IPL_REFLECTIONEFFECTTYPE_PARAMETRIC;
	const bool have_ir = ls->leak_outputs.ir != nullptr && ls->leak_outputs.irSize > 0 && ls->leak_outputs.numChannels > 0;
	const bool ready = ls->fx.leak != nullptr && ls->fx.leak_eq != nullptr && ls->leak_in_range.load() &&
			ls->leak_fx_type == type && (!needs_ir || have_ir);
	float eq[IPL_NUM_BANDS];
	leak_eq_now(gs, eq);
	if (snap) {
		leak_gain = ready ? 1.0f : 0.0f;
	}
	leak_gain = step_toward(leak_gain, ready ? 1.0f : 0.0f, block_seconds / kReflectionFadeSeconds);
	const bool mute = gs->leak_mute.load();
	if (!leak_was_on) {
		// Starts once the ear has settled, with nothing from another place left to fade.
		if (mute || !ready) {
			leak_gain = 0.0f;
			return;
		}
		leak_ear_gain = 1.0f;
	}
	const float ear_from = leak_ear_gain;
	leak_ear_gain = step_toward(leak_ear_gain, mute ? 0.0f : 1.0f, block_seconds / (mute ? kEarFadeOutSeconds : kEarFadeInSeconds));
	if (ls->fx.leak == nullptr || ls->fx.leak_eq == nullptr || leak_gain <= 0.0f || (needs_ir && !have_ir)) {
		leak_was_on = false;
		return;
	}
	if (!leak_was_on && history_blocks > 0 && !may_catch_up(gs)) {
		leak_gain = 0.0f;
		return;
	}
	const float ease = leak_was_on ? ease_factor(block_seconds, kLeakEaseSeconds) : 1.0f;
	ls->leak_outputs.type = type;
	if (!needs_ir) {
		ls->leak_outputs.numChannels = ambisonic_channels_from(ls->cfg.ambisonics_order);
		ls->leak_outputs.irSize = int(SteamAudioConfig::max_refl_duration * float(gs->audio_cfg.samplingRate));
	}
	if (!leak_was_on) {
		iplReflectionEffectReset(ls->fx.leak);
		iplDirectEffectReset(ls->fx.leak_eq);
		catch_up_reverb(gs, ls, history_capacity, ls->fx.leak, ls->leak_outputs, ls->bufs.leak_ambi, eq);
		if (blocks_played <= history_capacity) {
			leak_gain = 1.0f;
		}
	}
	leak_was_on = true;
	IPLDirectEffectParams params{};
	params.flags = static_cast<IPLDirectEffectFlags>(IPL_DIRECTEFFECTFLAGS_APPLYOCCLUSION | IPL_DIRECTEFFECTFLAGS_APPLYTRANSMISSION);
	params.transmissionType = IPL_TRANSMISSIONTYPE_FREQDEPENDENT;
	params.occlusion = 0.0f;
	for (int i = 0; i < IPL_NUM_BANDS; i++) {
		eased_leak_eq[i] += ease * (eq[i] - eased_leak_eq[i]);
		params.transmission[i] = std::clamp(eased_leak_eq[i] * leak_gain, 0.0f, 1.0f);
	}
	iplDirectEffectApply(ls->fx.leak_eq, &params, &ls->bufs.mono, &ls->bufs.leak_mono);
	iplReflectionEffectApply(ls->fx.leak, &ls->leak_outputs, &ls->bufs.leak_mono, &ls->bufs.leak_ambi, nullptr);
	ramp_buffer(ls->bufs.leak_ambi, ear_from, leak_ear_gain);
	iplAudioBufferMix(gs->ctx, &ls->bufs.leak_ambi, &ls->bufs.refl_ambi);
}

// Drains what the effects are still holding after the source has run out. Each effect reports
// whether it has more; the extra blocks past that flush the HRTF decoders, which have no tail of
// their own to ask for.
int SteamAudioStreamPlayback::process_tail_block(GlobalSteamAudioState *gs, LocalSteamAudioState *ls) {
	if (tail_done) {
		return 0;
	}
	if (!tail_active) {
		tail_active = true;
		tail_blocks = 0;
		tail_drain = 2;
	}
	const int block = gs->audio_cfg.frameSize;
	if (int(pending.size()) < block) {
		pending.resize(block);
	}
	// The effects say when they are done; this only bounds a tail that never ends.
	const int limit = int(kMaxTailSeconds * float(gs->audio_cfg.samplingRate)) / block;
	if (tail_blocks++ > limit) {
		tail_active = false;
		tail_done = true;
		return 0;
	}

	IPLAmbisonicsDecodeEffectParams dec_params{};
	dec_params.orientation = listener_now(gs);
	dec_params.order = ls->cfg.ambisonics_order;
	dec_params.hrtf = gs->hrtf;
	dec_params.binaural = IPL_TRUE;

	bool remaining = false;
	if (iplDirectEffectGetTail(ls->fx.direct, &ls->bufs.direct) == IPL_AUDIOEFFECTSTATE_TAILREMAINING) {
		remaining = true;
	}
	scale_buffer(ls->bufs.direct, ls->cfg.direct_mix);
	// The binaural effect's own convolution tail drains through the extra blocks fed below.
	render_direct(gs, ls, direction_now);

	if (path_was_on) {
		if (iplDirectEffectGetTail(ls->fx.path_eq, &ls->bufs.path_mono) == IPL_AUDIOEFFECTSTATE_TAILREMAINING) {
			remaining = true;
		}
		IPLBinauralEffectParams binaural{};
		binaural.direction = unit_or_ahead(path_direction_now);
		binaural.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
		binaural.spatialBlend = 1.0f;
		binaural.hrtf = gs->hrtf;
		iplBinauralEffectApply(ls->fx.path_binaural, &binaural, &ls->bufs.path_mono, &ls->bufs.path_out);
		iplAudioBufferMix(gs->ctx, &ls->bufs.path_out, &ls->bufs.out);
	}

	if (ls->cfg.is_reflection_on && refl_was_on) {
		std::lock_guard<std::mutex> refl_lock(gs->refl_ir_lock);
		if (ls->fx.refl != nullptr) {
			if (iplReflectionEffectGetTail(ls->fx.refl, &ls->bufs.refl_ambi, nullptr) == IPL_AUDIOEFFECTSTATE_TAILREMAINING) {
				remaining = true;
			}
			scale_buffer(ls->bufs.refl_ambi, ear_gain * hidden_boost);
			if (leak_was_on && ls->fx.leak != nullptr) {
				if (iplReflectionEffectGetTail(ls->fx.leak, &ls->bufs.leak_ambi, nullptr) == IPL_AUDIOEFFECTSTATE_TAILREMAINING) {
					remaining = true;
				}
				if (leak_ear_gain < 1.0f) {
					scale_buffer(ls->bufs.leak_ambi, leak_ear_gain);
				}
				iplAudioBufferMix(gs->ctx, &ls->bufs.leak_ambi, &ls->bufs.refl_ambi);
			}
			IPLAmbisonicsDecodeEffectParams refl_dec_params = dec_params;
			refl_dec_params.order = ls->last_refl_order;
			iplAmbisonicsDecodeEffectApply(ls->fx.refl_dec, &refl_dec_params, &ls->bufs.refl_ambi, &ls->bufs.refl_out);
			scale_buffer(ls->bufs.refl_out, reflection_send(ls, direct_now) * refl_gain);
			iplAudioBufferMix(gs->ctx, &ls->bufs.refl_out, &ls->bufs.out);
		}
	}

	if (remaining) {
		tail_drain = 2;
	} else if (--tail_drain <= 0) {
		tail_active = false;
		tail_done = true;
	}

	for (int i = 0; i < block; i++) {
		pending[i].left = ls->bufs.out.data[0][i];
		pending[i].right = ls->bufs.out.data[1][i];
	}
	return block;
}

void SteamAudioStreamPlayback::_bind_methods() {
	ClassDB::bind_method(D_METHOD("play_stream", "stream", "from_offset", "volume_db", "pitch_scale"), &SteamAudioStreamPlayback::play_stream, DEFVAL(0), DEFVAL(0), DEFVAL(1.0));
}

int SteamAudioStreamPlayback::play_stream(const Ref<AudioStream> &p_stream, float p_from_offset, float p_volume_db, float p_pitch_scale) {
	// Volume and pitch live on the player, which has already applied them by the time this runs.
	(void)p_volume_db;
	(void)p_pitch_scale;
	restart(p_stream, p_from_offset);
	return 0;
}

void SteamAudioStreamPlayback::restart(const Ref<AudioStream> &p_stream, float p_from_offset) {
	if (Engine::get_singleton()->is_editor_hint() || p_stream.is_null()) {
		return;
	}

	Ref<AudioStreamPlayback> playback = p_stream->instantiate_playback();
	playback->start(p_from_offset);
	Ref<AudioStream> old_stream = p_stream;
	{
		std::lock_guard<std::mutex> lock(mux);
		std::swap(stream, old_stream);
		std::swap(stream_playback, playback);
		reset_queue();
		source_done = false;
		tail_active = false;
		tail_done = false;
		tail_requested.store(false);
		begin_sound();
	}
	// The previous stream and playback are dropped here, outside the lock.
}

void SteamAudioStreamPlayback::_start(double from_pos) {
	Ref<AudioStream> to_start;
	{
		std::lock_guard<std::mutex> lock(mux);
		if (stream_playback.is_valid()) {
			if (!stream_playback->is_playing()) {
				stream_playback->start(from_pos);
				begin_sound();
				is_active.store(true);
			}
			return;
		}
		to_start = stream;
	}
	if (to_start.is_valid()) {
		is_active.store(true);
		restart(to_start, float(from_pos));
	}
}

void SteamAudioStreamPlayback::release_inner() {
	Ref<AudioStreamPlayback> playback;
	Ref<AudioStream> inner;
	{
		std::lock_guard<std::mutex> lock(mux);
		is_active.store(false);
		tail_active = false;
		tail_done = true;
		std::swap(stream_playback, playback);
		std::swap(stream, inner);
	}
}

void SteamAudioStreamPlayback::_stop() {
	std::lock_guard<std::mutex> lock(mux);
	is_active.store(false);
	tail_active = false;
	tail_done = true;
	if (stream_playback.is_valid() && stream_playback->is_playing()) {
		stream_playback->stop();
	}
}

bool SteamAudioStreamPlayback::_is_playing() const { return is_active; }

void SteamAudioStreamPlayback::set_stream(Ref<AudioStream> p_stream) {
	std::lock_guard<std::mutex> lock(mux);
	stream = p_stream;
}

Ref<AudioStreamPlayback> SteamAudioStreamPlayback::get_stream_playback() {
	std::lock_guard<std::mutex> lock(mux);
	return stream_playback;
}
