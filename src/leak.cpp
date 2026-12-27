#include "config.hpp"
#include "godot_cpp/classes/time.hpp"
#include "phonon.h"
#include "server.hpp"
#include "steam_audio.hpp"
#include <algorithm>
#include <array>
#include <cmath>

// Reverb through partitions; see GlobalSteamAudioState::leak_sim.
namespace {
constexpr int kScoutDirections = 32;
constexpr int kScoutSteps = 12;
constexpr float kScoutStep = 0.25f;
// Surfaces counted along one scout line. Steam Audio traces from both ends and counts a slab's faces
// two or three times, so one partition takes up to three and what comes after it needs more.
constexpr int kScoutHits = 6;
constexpr uint64_t kScoutIntervalMs = 150;
// Open air needed behind a partition, along the line, for there to be a space to hear from.
constexpr float kLeakMinFree = 1.0f;
constexpr float kLeakMaxDepth = 1.25f;
// Below these a partition, or the leak through it, is not worth a reflection pass.
constexpr float kLeakMinTransmission = 0.03f;
constexpr float kLeakMinGain = 0.01f;
// Ears found within this of the chosen one hear the same space: the share of directions they
// cover is how much of the listener's surroundings the partition makes up.
constexpr float kLeakSameSpace = 3.0f;
// The ear stays where it is while a candidate near it is about as good as the best, so walking
// about does not hop it between rooms.
constexpr float kLeakKeepRadius = 1.0f;
constexpr float kLeakKeepScore = 0.7f;
// An ear must have open air around it: in the hollow of a wall or a closet's upper shelf, the
// stretch beyond the partition was free along one line only.
constexpr int kEarChecks = 14;
constexpr float kEarCheckDistance = 0.9f;
constexpr int kEarMinOpen = 9;
// A source is shut in with fewer free directions than the corner of a room leaves one on its floor.
constexpr int kSourceMinOpen = 4;
constexpr int kEarMaxTries = 4;
// Only sources the listener does not see well get the leak: what is in plain view already has its
// reverb, and the leak pass costs per source more than per ray.
constexpr int kMaxLeakSources = 6;
constexpr float kLeakMinHidden = 0.05f;
// Sources checked for walls around them per scout, the longest unchecked first, and how hidden
// one must be: a source the listener half sees shares the room with it.
constexpr int kSourceChecksPerScout = 3;
constexpr uint64_t kSourceCheckMs = 300;
constexpr float kSourceMinHidden = 0.5f;
// Switched at once, a source shut in went from silence to its full reverb in one block (+84 dB).
// The mix fades out over kEarFadeOutSeconds (stream.cpp) before the switch; an ear in use is kept
// with less open air behind its partition, so the edge does not flicker.
constexpr uint64_t kEarFadeOutMs = 300;
constexpr float kEarKeepFree = 0.6f;
constexpr int kMaxLeakCreationsPerTick = 2;
constexpr uint64_t kLeakKeepMs = 3000;

IPLVector3 scout_direction(int i) {
	const float golden = 2.39996323f;
	const float y = 1.0f - (float(i) + 0.5f) * 2.0f / float(kScoutDirections);
	const float r = std::sqrt(std::max(0.0f, 1.0f - y * y));
	const float phi = golden * float(i);
	return IPLVector3{ std::cos(phi) * r, y, std::sin(phi) * r };
}

float mean_of(const float *bands) {
	return (bands[0] + bands[1] + bands[2]) / 3.0f;
}

// Whether a line still crosses only the partition: its faces counted once more or less change what
// comes through to T^r (direct_simulator.cpp takes the root of the product past one hit), the same r
// in every band. Anything else on the line changes the bands unevenly, or r past two.
bool same_partition(const float *t, const float *partition) {
	float first_r = -1.0f;
	for (int i = 0; i < IPL_NUM_BANDS; i++) {
		if (partition[i] >= 0.999f || partition[i] <= 0.0f || t[i] <= 0.0f || t[i] >= 0.999f) {
			if (std::fabs(t[i] - partition[i]) > 1e-3f) {
				return false;
			}
			continue;
		}
		const float r = std::log(t[i]) / std::log(partition[i]);
		if (r < 0.6f || r > 2.1f || (first_r >= 0.0f && std::fabs(r - first_r) > 0.06f * first_r)) {
			return false;
		}
		first_r = r;
	}
	return true;
}

float distance_sq(const IPLVector3 &a, const IPLVector3 &b) {
	const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
	return dx * dx + dy * dy + dz * dz;
}

IPLVector3 along(const IPLVector3 &origin, const IPLVector3 &dir, float distance) {
	return IPLVector3{ origin.x + dir.x * distance, origin.y + dir.y * distance, origin.z + dir.z * distance };
}

IPLVector3 ear_check_direction(int i) {
	static const float d = 0.57735027f;
	static const IPLVector3 dirs[kEarChecks] = {
		{ 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 },
		{ d, d, d }, { d, d, -d }, { d, -d, d }, { d, -d, -d }, { -d, d, d }, { -d, d, -d }, { -d, -d, d }, { -d, -d, -d },
	};
	return dirs[i];
}

IPLCoordinateSpace3 point_at(const IPLVector3 &origin) {
	IPLCoordinateSpace3 coords{};
	coords.origin = origin;
	coords.right = IPLVector3{ 1.0f, 0.0f, 0.0f };
	coords.up = IPLVector3{ 0.0f, 1.0f, 0.0f };
	coords.ahead = IPLVector3{ 0.0f, 0.0f, -1.0f };
	return coords;
}

struct LeakCandidate {
	IPLVector3 pos;
	float through[IPL_NUM_BANDS];
	float score;
};
} // namespace

// The first kEarChecks scout sources around the ear, the rest silenced by the caller.
bool SteamAudioServer::ear_is_open(const IPLVector3 &ear, int min_open) {
	for (int i = 0; i < kEarChecks; i++) {
		IPLSimulationInputs inputs{};
		inputs.flags = IPL_SIMULATIONFLAGS_DIRECT;
		inputs.directFlags = IPL_DIRECTSIMULATIONFLAGS_OCCLUSION;
		inputs.occlusionType = IPL_OCCLUSIONTYPE_RAYCAST;
		inputs.source = point_at(along(ear, ear_check_direction(i), kEarCheckDistance));
		iplSourceSetInputs(scout_sources[size_t(i)], IPL_SIMULATIONFLAGS_DIRECT, &inputs);
	}
	IPLSimulationSharedInputs shared{};
	shared.listener = point_at(ear);
	iplSimulatorSetSharedInputs(global_state.scout_sim, IPL_SIMULATIONFLAGS_DIRECT, &shared);
	iplSimulatorRunDirect(global_state.scout_sim);
	int open = 0;
	for (int i = 0; i < kEarChecks; i++) {
		IPLSimulationOutputs out{};
		iplSourceGetOutputs(scout_sources[size_t(i)], IPL_SIMULATIONFLAGS_DIRECT, &out);
		open += out.direct.occlusion >= 0.5f ? 1 : 0;
	}
	return open >= min_open;
}

void SteamAudioServer::create_scout() {
	if (global_state.scout_sim == nullptr) {
		return;
	}
	IPLSourceSettings cfg{};
	cfg.flags = IPL_SIMULATIONFLAGS_DIRECT;
	for (int i = 0; i < kScoutDirections * kScoutSteps; i++) {
		IPLSource source = nullptr;
		if (iplSourceCreate(global_state.scout_sim, &cfg, &source) != IPL_STATUS_SUCCESS || source == nullptr) {
			break;
		}
		iplSourceAdd(source, global_state.scout_sim);
		scout_sources.push_back(source);
	}
	iplSimulatorCommit(global_state.scout_sim);
}

// Game thread, after the scene's changes are flushed. Like the direct simulator, the scout may run
// while the worker traces: both only read the scene.
void SteamAudioServer::place_scout(const IPLVector3 &origin) {
	for (int k = 0; k < kScoutDirections; k++) {
		const IPLVector3 dir = scout_direction(k);
		for (int s = 0; s < kScoutSteps; s++) {
			IPLSimulationInputs inputs{};
			inputs.flags = IPL_SIMULATIONFLAGS_DIRECT;
			inputs.directFlags = static_cast<IPLDirectSimulationFlags>(
					IPL_DIRECTSIMULATIONFLAGS_OCCLUSION | IPL_DIRECTSIMULATIONFLAGS_TRANSMISSION);
			inputs.occlusionType = IPL_OCCLUSIONTYPE_RAYCAST;
			inputs.numTransmissionRays = kScoutHits;
			inputs.source = point_at(along(origin, dir, float(s + 1) * kScoutStep));
			iplSourceSetInputs(scout_sources[size_t(k * kScoutSteps + s)], IPL_SIMULATIONFLAGS_DIRECT, &inputs);
		}
	}
	IPLSimulationSharedInputs shared{};
	shared.listener = point_at(origin);
	iplSimulatorSetSharedInputs(global_state.scout_sim, IPL_SIMULATIONFLAGS_DIRECT, &shared);
	iplSimulatorRunDirect(global_state.scout_sim);
}

// Along each line: the first surface it crosses, what that lets through, and how far the air beyond
// stays open (until what it lets through changes, i.e. the line crosses something else). A
// partition with at least kLeakMinFree of it is a candidate, its ear placed in that open stretch.
void SteamAudioServer::read_scout(const IPLVector3 &origin, uint64_t now) {
	std::array<LeakCandidate, kScoutDirections> found;
	int count = 0;
	for (int k = 0; k < kScoutDirections; k++) {
		int first = -1;
		int end = kScoutSteps;
		float through[IPL_NUM_BANDS] = { 1.0f, 1.0f, 1.0f };
		for (int s = 0; s < kScoutSteps; s++) {
			IPLSimulationOutputs out{};
			iplSourceGetOutputs(scout_sources[size_t(k * kScoutSteps + s)], IPL_SIMULATIONFLAGS_DIRECT, &out);
			if (first < 0) {
				if (out.direct.occlusion < 0.5f) {
					first = s;
					std::copy(out.direct.transmission, out.direct.transmission + IPL_NUM_BANDS, through);
				}
				continue;
			}
			if (!same_partition(out.direct.transmission, through)) {
				end = s;
				break;
			}
			// The fewest faces counted is closest to the material itself.
			for (int b = 0; b < IPL_NUM_BANDS; b++) {
				through[b] = std::max(through[b], out.direct.transmission[b]);
			}
		}
		if (first < 0) {
			continue;
		}
		const float free = float(end - first) * kScoutStep;
		if (free < kLeakMinFree || mean_of(through) < kLeakMinTransmission) {
			continue;
		}
		const float partition = (float(first) + 0.5f) * kScoutStep;
		LeakCandidate &c = found[size_t(count++)];
		c.pos = along(origin, scout_direction(k), partition + std::min(free * 0.5f, kLeakMaxDepth));
		std::copy(through, through + IPL_NUM_BANDS, c.through);
		// More open air behind it, more of a space there to hear.
		c.score = mean_of(through) * std::min(free, 2.5f);
	}
	std::sort(found.begin(), found.begin() + count, [](const LeakCandidate &a, const LeakCandidate &b) { return a.score > b.score; });

	// The ear checks use a few of the scout's sources; the rest stay quiet until the next scout.
	IPLSimulationInputs none{};
	for (size_t i = kEarChecks; i < scout_sources.size(); i++) {
		iplSourceSetInputs(scout_sources[i], IPL_SIMULATIONFLAGS_DIRECT, &none);
	}
	const LeakCandidate *chosen = nullptr;
	if (count > 0 && proxy_active) {
		const LeakCandidate *near = nullptr;
		for (int i = 0; i < count; i++) {
			if (near == nullptr || distance_sq(found[size_t(i)].pos, proxy_pos) < distance_sq(near->pos, proxy_pos)) {
				near = &found[size_t(i)];
			}
		}
		if (distance_sq(near->pos, proxy_pos) <= kLeakKeepRadius * kLeakKeepRadius && near->score >= kLeakKeepScore * found[0].score &&
				ear_is_open(near->pos, kEarMinOpen)) {
			chosen = near;
		}
	}
	for (int i = 0; chosen == nullptr && i < std::min(count, kEarMaxTries); i++) {
		if (ear_is_open(found[size_t(i)].pos, kEarMinOpen)) {
			chosen = &found[size_t(i)];
		}
	}

	// Another space: the ear stays, muted, until the mix has faded, unless this place is the better one
	// again by then.
	if (chosen != nullptr && proxy_active && distance_sq(chosen->pos, proxy_pos) > kLeakKeepRadius * kLeakKeepRadius) {
		if (proxy_mute_since == 0) {
			proxy_mute_since = now;
		}
		if (now - proxy_mute_since < kEarFadeOutMs) {
			update_leak_mute();
			return;
		}
		proxy_epoch++;
	}
	proxy_mute_since = 0;
	update_leak_mute();

	float eq[IPL_NUM_BANDS] = { 0.0f, 0.0f, 0.0f };
	float coverage = 0.0f;
	if (chosen != nullptr) {
		int same = 0;
		float sum[IPL_NUM_BANDS] = { 0.0f, 0.0f, 0.0f };
		for (int i = 0; i < count; i++) {
			if (distance_sq(found[size_t(i)].pos, chosen->pos) <= kLeakSameSpace * kLeakSameSpace) {
				same++;
				for (int b = 0; b < IPL_NUM_BANDS; b++) {
					sum[b] += found[size_t(i)].through[b];
				}
			}
		}
		coverage = float(same) / float(kScoutDirections);
		// Energy arrives in proportion to the solid angle the partition fills; the gain is its root.
		const float share = std::sqrt(coverage);
		for (int b = 0; b < IPL_NUM_BANDS; b++) {
			eq[b] = sum[b] / float(same) * share;
		}
	}
	const bool active = chosen != nullptr && mean_of(eq) >= kLeakMinGain;
	if (active) {
		proxy_pos = chosen->pos;
		proxy_coverage = coverage;
		std::copy(eq, eq + IPL_NUM_BANDS, proxy_eq);
	} else {
		proxy_coverage = 0.0f;
		std::fill(proxy_eq, proxy_eq + IPL_NUM_BANDS, 0.0f);
	}
	proxy_active = active;
	std::lock_guard<std::mutex> lock(global_state.listener_mux);
	std::copy(proxy_eq, proxy_eq + IPL_NUM_BANDS, global_state.leak_eq);
}

static void set_refl_through(LocalSteamAudioState *ls, const float *through) {
	std::lock_guard<std::mutex> lock(ls->direct_mux);
	std::copy(through, through + IPL_NUM_BANDS, ls->refl_through);
}

// The line from a shut-in source toward the listener: the first wall it crosses, if that lets sound
// through, and a point in open air past it, before the listener.
bool SteamAudioServer::find_source_ear(LocalSteamAudioState *ls, const IPLVector3 &listener_pos, IPLVector3 &ear, float *through, bool keep) {
	const IPLVector3 from = ls->sim_coords.origin;
	if (ear_is_open(from, kSourceMinOpen)) {
		return false;
	}
	const float dx = listener_pos.x - from.x, dy = listener_pos.y - from.y, dz = listener_pos.z - from.z;
	const float length = std::sqrt(dx * dx + dy * dy + dz * dz);
	if (!(length > kScoutStep)) {
		return false;
	}
	const IPLVector3 dir{ dx / length, dy / length, dz / length };
	const int steps = std::min(kScoutSteps, int(length / kScoutStep));
	for (int s = 0; s < steps; s++) {
		IPLSimulationInputs inputs{};
		inputs.flags = IPL_SIMULATIONFLAGS_DIRECT;
		inputs.directFlags = static_cast<IPLDirectSimulationFlags>(
				IPL_DIRECTSIMULATIONFLAGS_OCCLUSION | IPL_DIRECTSIMULATIONFLAGS_TRANSMISSION);
		inputs.occlusionType = IPL_OCCLUSIONTYPE_RAYCAST;
		inputs.numTransmissionRays = kScoutHits;
		inputs.source = point_at(along(from, dir, float(s + 1) * kScoutStep));
		iplSourceSetInputs(scout_sources[size_t(s)], IPL_SIMULATIONFLAGS_DIRECT, &inputs);
	}
	IPLSimulationInputs none{};
	for (int s = steps; s < kEarChecks; s++) {
		iplSourceSetInputs(scout_sources[size_t(s)], IPL_SIMULATIONFLAGS_DIRECT, &none);
	}
	IPLSimulationSharedInputs shared{};
	shared.listener = point_at(from);
	iplSimulatorSetSharedInputs(global_state.scout_sim, IPL_SIMULATIONFLAGS_DIRECT, &shared);
	iplSimulatorRunDirect(global_state.scout_sim);

	int first = -1;
	int end = steps;
	for (int b = 0; b < IPL_NUM_BANDS; b++) {
		through[b] = 1.0f;
	}
	for (int s = 0; s < steps; s++) {
		IPLSimulationOutputs out{};
		iplSourceGetOutputs(scout_sources[size_t(s)], IPL_SIMULATIONFLAGS_DIRECT, &out);
		if (first < 0) {
			if (out.direct.occlusion < 0.5f) {
				first = s;
				std::copy(out.direct.transmission, out.direct.transmission + IPL_NUM_BANDS, through);
			}
			continue;
		}
		if (!same_partition(out.direct.transmission, through)) {
			end = s;
			break;
		}
		for (int b = 0; b < IPL_NUM_BANDS; b++) {
			through[b] = std::max(through[b], out.direct.transmission[b]);
		}
	}
	if (first < 0 || mean_of(through) < kLeakMinTransmission) {
		return false;
	}
	const float free = float(end - first) * kScoutStep;
	// Short of kLeakMinFree only where the listener itself stands in that open stretch.
	if (free < (keep ? kEarKeepFree : kLeakMinFree) && end < steps) {
		return false;
	}
	const float partition = (float(first) + 0.5f) * kScoutStep;
	ear = along(from, dir, partition + std::min(free * 0.5f, kLeakMaxDepth));
	return ear_is_open(ear, kEarMinOpen);
}

void SteamAudioServer::switch_source_ear(LocalSteamAudioState *ls, uint64_t now) {
	static const float open[IPL_NUM_BANDS] = { 1.0f, 1.0f, 1.0f };
	// No reverb yet, so nothing to fade out: a sound just begun gets it from the right place at once.
	const bool silent = !ls->refl_in_range.load();
	if (ls->ear_found == ls->source_ear_valid) {
		ls->ear_mute_since = 0;
	} else if (ls->ear_mute_since == 0 && !silent) {
		ls->ear_mute_since = now;
	} else if (silent || now - ls->ear_mute_since >= kEarFadeOutMs) {
		ls->source_ear_valid = ls->ear_found;
		ls->source_ear = ls->found_ear;
		set_refl_through(ls, ls->ear_found ? ls->found_through : open);
		ls->ear_epoch++;
		ls->ear_epoch_mix.store(ls->ear_epoch);
		ls->ear_mute_since = 0;
	}
	ls->update_ear_mute();
}

// After read_scout, which leaves the scout's sources for the ear checks.
void SteamAudioServer::check_source_ears(const IPLVector3 &listener_pos, uint64_t now) {
	ear_queue.clear();
	for (auto ls : local_states) {
		if (!ls->sim_audible) {
			// It keeps its ear as it keeps its last reverb, and is checked again once heard.
			ls->source_ear_at = 0;
			continue;
		}
		const float hidden = ls->cfg.is_reflection_on && ls->cfg.is_occlusion_on ? 1.0f - ls->direct_outputs.occlusion : 0.0f;
		if (hidden < kSourceMinHidden) {
			ls->ear_found = false;
			ls->source_ear_at = 0;
		} else if (ls->source_ear_at == 0 || now - ls->source_ear_at >= kSourceCheckMs) {
			ear_queue.emplace_back(ls->source_ear_at, ls);
		}
	}
	std::sort(ear_queue.begin(), ear_queue.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
	for (size_t i = 0; i < ear_queue.size() && int(i) < kSourceChecksPerScout; i++) {
		LocalSteamAudioState *ls = ear_queue[i].second;
		ls->source_ear_at = now;
		ls->ear_found = find_source_ear(ls, listener_pos, ls->found_ear, ls->found_through, ls->ear_found);
		// An ear in use follows the listener as it walks; only coming and going is faded.
		if (ls->ear_found && ls->source_ear_valid) {
			ls->source_ear = ls->found_ear;
			set_refl_through(ls, ls->found_through);
		}
	}
	for (auto ls : local_states) {
		if (ls->sim_audible) {
			switch_source_ear(ls, now);
		}
	}
}

void SteamAudioServer::scout(const IPLVector3 &origin) {
	if (global_state.scout_sim == nullptr || scout_sources.size() != size_t(kScoutDirections * kScoutSteps)) {
		return;
	}
	const uint64_t now = Time::get_singleton()->get_ticks_msec();
	if (scout_at != 0 && now - scout_at < kScoutIntervalMs) {
		// A sound just begun does not wait: its reverb would start from the wrong place.
		const bool fresh = std::any_of(local_states.begin(), local_states.end(), [](const LocalSteamAudioState *ls) {
			return ls->sim_audible && ls->source_ear_at == 0 && !ls->refl_in_range.load() && ls->cfg.is_reflection_on &&
					ls->cfg.is_occlusion_on && 1.0f - ls->direct_outputs.occlusion >= kSourceMinHidden;
		});
		if (fresh) {
			check_source_ears(origin, now);
		}
		return;
	}
	scout_at = now;
	place_scout(origin);
	read_scout(origin, now);
	check_source_ears(origin, now);
}

// Worker idle, after set_reflection_inputs: the loudest sources that hold a reflection slot are
// simulated again from the ear beyond the partition. Their leak resources go a while after they
// stop being, so a partition that comes and goes does not remake them every pass.
int SteamAudioServer::set_leak_inputs(uint64_t now) {
	if (global_state.leak_sim == nullptr) {
		return 0;
	}
	leak_chosen.clear();
	bool changed = false;
	int creations = 0;
	leak_ranked.clear();
	if (proxy_active) {
		for (auto &candidate : refl_candidates) {
			LocalSteamAudioState *ls = candidate.second;
			if (!ls->refl_in_sim || ls->refl_swap_at != 0 || ls->fx.refl == nullptr) {
				continue;
			}
			// Written on this thread by tick(), so read without the lock.
			const float hidden = ls->cfg.is_occlusion_on ? 1.0f - ls->direct_outputs.occlusion : 0.0f;
			if (hidden < kLeakMinHidden) {
				continue;
			}
			// The ones already in keep a head start, like the other budgets.
			leak_ranked.emplace_back(-ls->loudness * hidden * (ls->leak_in_sim ? 2.0f : 1.0f), ls);
		}
		std::sort(leak_ranked.begin(), leak_ranked.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
		for (auto &ranked : leak_ranked) {
			if (int(leak_chosen.size()) >= kMaxLeakSources) {
				break;
			}
			LocalSteamAudioState *ls = ranked.second;
			if (ls->src.leak_src != nullptr && ls->leak_fx_type != ls->refl_fx_type) {
				release_leak_resources(ls);
				changed = true;
			}
			if (ls->src.leak_src == nullptr) {
				if (creations >= kMaxLeakCreationsPerTick) {
					continue;
				}
				creations++;
				if (!create_leak_resources(ls, ls->refl_fx_type, changed)) {
					continue;
				}
			}
			IPLSimulationInputs inputs = reflection_inputs(ls);
			iplSourceSetInputs(ls->src.leak_src, IPL_SIMULATIONFLAGS_REFLECTIONS, &inputs);
			ls->leak_in_sim = true;
			ls->leak_last_held = now;
			leak_chosen.push_back(ls);
		}
	}
	for (auto ls : local_states) {
		if (ls->src.leak_src == nullptr || std::find(leak_chosen.begin(), leak_chosen.end(), ls) != leak_chosen.end()) {
			continue;
		}
		if (ls->leak_in_sim) {
			IPLSimulationInputs none{};
			iplSourceSetInputs(ls->src.leak_src, IPL_SIMULATIONFLAGS_REFLECTIONS, &none);
			ls->leak_in_sim = false;
		}
		if (now - ls->leak_last_held > kLeakKeepMs) {
			release_leak_resources(ls);
			changed = true;
		}
	}
	if (changed) {
		iplSimulatorCommit(global_state.leak_sim);
	}
	stat_leak_srcs.store(int(leak_chosen.size()));
	return int(leak_chosen.size());
}

// Game thread, worker idle; the caller commits the leak simulator.
bool SteamAudioServer::create_leak_resources(LocalSteamAudioState *ls, IPLReflectionEffectType type, bool &added) {
	IPLSource source = take_source(global_state.leak_sim, spare_leak_sources, added);
	if (source == nullptr) {
		return false;
	}
	IPLReflectionEffect effect = make_reflection_effect(type);
	IPLDirectEffectSettings eq_cfg{};
	eq_cfg.numChannels = 1;
	IPLDirectEffect eq = nullptr;
	if (effect == nullptr || iplDirectEffectCreate(global_state.ctx, &global_state.audio_cfg, &eq_cfg, &eq) != IPL_STATUS_SUCCESS) {
		recycle_effect(effect, type);
		recycle_source(global_state.leak_sim, spare_leak_sources, source);
		return false;
	}
	ls->src.leak_src = source;
	{
		std::lock_guard<std::mutex> lock(global_state.refl_ir_lock);
		ls->fx.leak = effect;
		ls->fx.leak_eq = eq;
		ls->leak_fx_type = type;
		ls->leak_outputs = IPLReflectionEffectParams{};
		ls->leak_in_range.store(false);
	}
	if (type != IPL_REFLECTIONEFFECTTYPE_PARAMETRIC) {
		stat_conv_effects.fetch_add(1);
	}
	return true;
}

// Game thread. The mix is off the effects and the impulse response once this returns.
void SteamAudioServer::take_leak_effects(LocalSteamAudioState *ls) {
	IPLReflectionEffect effect = nullptr;
	IPLDirectEffect eq = nullptr;
	IPLReflectionEffectType type;
	{
		std::lock_guard<std::mutex> lock(global_state.refl_ir_lock);
		effect = ls->fx.leak;
		eq = ls->fx.leak_eq;
		type = ls->leak_fx_type;
		ls->fx.leak = nullptr;
		ls->fx.leak_eq = nullptr;
		// Its impulse response lives in the source about to be released.
		ls->leak_outputs = IPLReflectionEffectParams{};
		ls->leak_in_range.store(false);
	}
	if (effect != nullptr && type != IPL_REFLECTIONEFFECTTYPE_PARAMETRIC) {
		stat_conv_effects.fetch_sub(1);
	}
	recycle_effect(effect, type);
	iplDirectEffectRelease(&eq);
	ls->leak_in_sim = false;
}

// Game thread, worker idle; the caller commits the leak simulator.
void SteamAudioServer::release_leak_resources(LocalSteamAudioState *ls) {
	take_leak_effects(ls);
	if (ls->src.leak_src != nullptr) {
		recycle_source(global_state.leak_sim, spare_leak_sources, ls->src.leak_src);
	}
}
