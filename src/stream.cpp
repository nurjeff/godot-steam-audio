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

static IPLCoordinateSpace3 listener_now(GlobalSteamAudioState *gs) {
	std::lock_guard<std::mutex> lock(gs->listener_mux);
	return gs->listener_coords;
}

static void scale_buffer(IPLAudioBuffer &buffer, float gain) {
	for (int i = 0; i < buffer.numChannels; i++) {
		for (int j = 0; j < buffer.numSamples; j++) {
			buffer.data[i][j] *= gain;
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
	std::lock_guard<std::mutex> lock(ls->direct_mux);
	direct_now = ls->direct_outputs;
	direction_now = ls->hrtf_direction;
}

// How fast the mix follows the simulation (see eased in the header). Steam Audio eases the
// direct effect's overall gain over a few blocks on its own, but swaps its EQ within one, so a
// source going behind a wall changed its colour at once.
constexpr float kOcclusionEaseSeconds = 0.06f;
constexpr float kPathEaseSeconds = 0.08f;
constexpr float kPathFadeSeconds = 0.15f;
constexpr float kReflectionFadeSeconds = 0.25f;

static float ease_factor(float block_seconds, float seconds) {
	return 1.0f - std::exp(-block_seconds / seconds);
}

static float step_toward(float value, float target, float step) {
	return value < target ? std::min(target, value + step) : std::max(target, value - step);
}

void SteamAudioStreamPlayback::ease_direct(float ease) {
	eased_occlusion += ease * (direct_now.occlusion - eased_occlusion);
	direct_now.occlusion = eased_occlusion;
	for (int i = 0; i < IPL_NUM_BANDS; i++) {
		eased_transmission[i] += ease * (direct_now.transmission[i] - eased_transmission[i]);
		direct_now.transmission[i] = eased_transmission[i];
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

	snapshot(ls);
	const float block_seconds = float(block) / float(gs->audio_cfg.samplingRate);
	const bool snap = !eased;
	eased = true;
	ease_direct(snap ? 1.0f : ease_factor(block_seconds, kOcclusionEaseSeconds));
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

	// Parametric reverb carries decay times rather than an impulse response. Out of reflection
	// range the simulator stops updating this source, so reusing its last result would both cost
	// CPU and freeze the reverb in place.
	const IPLReflectionEffectType refl_type = effective_reflection_type(ls->cfg, SteamAudioConfig::reflection_type);
	const bool needs_ir = refl_type != IPL_REFLECTIONEFFECTTYPE_PARAMETRIC;
	// A route that goes, or a reflection slot that goes, fades out on what it last had; one that
	// comes fades in.
	const bool route = ls->cfg.is_pathing_on && ls->path_active.load();
	const bool slot = ls->cfg.is_reflection_on && ls->refl_in_range.load();
	if (snap) {
		path_gain = route ? 1.0f : 0.0f;
		refl_gain = slot ? 1.0f : 0.0f;
	}
	path_gain = step_toward(path_gain, route ? 1.0f : 0.0f, block_seconds / kPathFadeSeconds);
	refl_gain = step_toward(refl_gain, slot ? 1.0f : 0.0f, block_seconds / kReflectionFadeSeconds);
	const bool wants_paths = ls->cfg.is_pathing_on && path_gain > 0.0f;
	const bool wants_refl = ls->cfg.is_reflection_on && refl_gain > 0.0f;
	if (wants_paths || wants_refl) {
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
	const bool have_ir = ls->refl_outputs.ir != nullptr && ls->refl_outputs.irSize > 0 && ls->refl_outputs.numChannels > 0;
	const bool render_refl = wants_refl && (!needs_ir || have_ir);
	if (render_refl && !refl_was_on) {
		// What the convolution still holds is from the last time this source had a slot.
		iplReflectionEffectReset(ls->fx.refl);
	}
	refl_was_on = render_refl;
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
		iplReflectionEffectApply(ls->fx.refl, &ls->refl_outputs, &ls->bufs.mono, &ls->bufs.refl_ambi, nullptr);

		IPLAmbisonicsDecodeEffectParams refl_dec_params = dec_params;
		if (needs_ir) {
			refl_dec_params.order = ambisonic_order_from(ls->refl_outputs.numChannels);
		}
		ls->last_refl_order = refl_dec_params.order;
		iplAmbisonicsDecodeEffectApply(
				ls->fx.refl_dec, &refl_dec_params,
				&ls->bufs.refl_ambi, &ls->bufs.refl_out);
		scale_buffer(ls->bufs.refl_out, reflection_send(ls, direct_now) * refl_gain);
		iplAudioBufferMix(gs->ctx, &ls->bufs.refl_out, &ls->bufs.out);
	}
	gs->refl_ir_lock.unlock();

	for (int i = 0; i < block; i++) {
		pending[i].left = ls->bufs.out.data[0][i];
		pending[i].right = ls->bufs.out.data[1][i];
	}
	return block;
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
	const int limit = int(SteamAudioConfig::max_refl_duration * float(gs->audio_cfg.samplingRate)) / block + 16;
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
		if (iplReflectionEffectGetTail(ls->fx.refl, &ls->bufs.refl_ambi, nullptr) == IPL_AUDIOEFFECTSTATE_TAILREMAINING) {
			remaining = true;
		}
		IPLAmbisonicsDecodeEffectParams refl_dec_params = dec_params;
		refl_dec_params.order = ls->last_refl_order;
		iplAmbisonicsDecodeEffectApply(ls->fx.refl_dec, &refl_dec_params, &ls->bufs.refl_ambi, &ls->bufs.refl_out);
		scale_buffer(ls->bufs.refl_out, reflection_send(ls, direct_now) * refl_gain);
		iplAudioBufferMix(gs->ctx, &ls->bufs.refl_out, &ls->bufs.out);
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
		eased = false;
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
