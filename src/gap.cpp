#include "phonon.h"
#include "server.hpp"
#include "server_init.hpp"
#include "steam_audio.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>

// How much of a route a door leaves open. Steam Audio takes a route as soon as a single ray fits
// through, and then at full level: a door open by a hand's breadth let a voice through as loud as an
// open one. Its callbacks name each route's segments; where one passes geometry that moves, a bundle
// of rays around it tells which share of what the walls leave open that geometry leaves open too.
namespace {
constexpr int kGapFrom = 12;
constexpr int kGapTo = 24;
// The bundle: between two balls this far to either side of the door, or as far as the route goes.
constexpr float kGapRadius = 0.7f;
constexpr float kGapReach = 1.0f;
// Searched along where the sound arrives from, for a route found around a closed door.
constexpr float kGapMaxSearch = 12.0f;
constexpr size_t kGapMaxKnown = 8192;
constexpr float kSameLength = 0.02f;

float ms_since(std::chrono::steady_clock::time_point from) {
	return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - from).count();
}

IPLVector3 plus(const IPLVector3 &a, const IPLVector3 &b, float scale) {
	return IPLVector3{ a.x + b.x * scale, a.y + b.y * scale, a.z + b.z * scale };
}

float dot(const IPLVector3 &a, const IPLVector3 &b) {
	return a.x * b.x + a.y * b.y + a.z * b.z;
}

IPLVector3 cross(const IPLVector3 &a, const IPLVector3 &b) {
	return IPLVector3{ a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
}

bool same(const IPLVector3 &a, const IPLVector3 &b) {
	return a.x == b.x && a.y == b.y && a.z == b.z;
}

// Evenly through a ball; the first is its centre.
IPLVector3 ball_point(int i, int count) {
	if (i == 0) {
		return IPLVector3{};
	}
	const float t = (float(i) - 0.5f) / float(count - 1);
	const float y = 1.0f - 2.0f * t;
	const float ring = std::sqrt(std::max(0.0f, 1.0f - y * y));
	const float phi = 2.39996323f * float(i);
	const float shell = std::cbrt(std::fmod(float(i) * 0.754877666f, 1.0f));
	return IPLVector3{ std::cos(phi) * ring * shell, y * shell, std::sin(phi) * ring * shell };
}

// Moeller-Trumbore, both faces.
bool crosses(const IPLVector3 &from, const IPLVector3 &to, const IPLVector3 *triangle) {
	const IPLVector3 dir = plus(to, from, -1.0f);
	const IPLVector3 e1 = plus(triangle[1], triangle[0], -1.0f), e2 = plus(triangle[2], triangle[0], -1.0f);
	const IPLVector3 p = cross(dir, e2);
	const float det = dot(e1, p);
	if (std::fabs(det) < 1e-9f) {
		return false;
	}
	const IPLVector3 s = plus(from, triangle[0], -1.0f);
	const float u = dot(s, p) / det;
	if (u < 0.0f || u > 1.0f) {
		return false;
	}
	const IPLVector3 q = cross(s, e1);
	const float v = dot(dir, q) / det;
	const float t = dot(e2, q) / det;
	return v >= 0.0f && u + v <= 1.0f && t >= 0.0f && t <= 1.0f;
}
} // namespace

void GapShape::place(const IPLMatrix4x4 &to_world) {
	world.resize(corners.size());
	for (size_t i = 0; i < corners.size(); i++) {
		const IPLVector3 &c = corners[i];
		const auto &m = to_world.elements;
		world[i] = IPLVector3{ m[0][0] * c.x + m[0][1] * c.y + m[0][2] * c.z + m[0][3],
			m[1][0] * c.x + m[1][1] * c.y + m[1][2] * c.z + m[1][3],
			m[2][0] * c.x + m[2][1] * c.y + m[2][2] * c.z + m[2][3] };
		const IPLVector3 &w = world[i];
		low = i == 0 ? w : IPLVector3{ std::min(low.x, w.x), std::min(low.y, w.y), std::min(low.z, w.z) };
		high = i == 0 ? w : IPLVector3{ std::max(high.x, w.x), std::max(high.y, w.y), std::max(high.z, w.z) };
	}
}

bool GapShape::is_hit(const IPLVector3 &from, const IPLVector3 &to) const {
	if (std::min(from.x, to.x) > high.x || std::max(from.x, to.x) < low.x || std::min(from.y, to.y) > high.y ||
			std::max(from.y, to.y) < low.y || std::min(from.z, to.z) > high.z || std::max(from.z, to.z) < low.z) {
		return false;
	}
	for (size_t i = 0; i + 2 < world.size(); i += 3) {
		if (crosses(from, to, &world[i])) {
			return true;
		}
	}
	return false;
}

void SteamAudioServer::create_gap_probe(const IPLSceneSettings &scene_cfg) {
	global_state.gap_sim = create_simulator(global_state.ctx, global_state.audio_cfg, scene_cfg, IPL_SIMULATIONFLAGS_DIRECT);
	if (global_state.gap_sim == nullptr) {
		return;
	}
	iplSimulatorSetScene(global_state.gap_sim, global_state.scene);
	IPLSourceSettings cfg{};
	cfg.flags = IPL_SIMULATIONFLAGS_DIRECT;
	for (int i = 0; i < kGapTo; i++) {
		IPLSource source = nullptr;
		if (iplSourceCreate(global_state.gap_sim, &cfg, &source) != IPL_STATUS_SUCCESS || source == nullptr) {
			break;
		}
		iplSourceAdd(source, global_state.gap_sim);
		gap_sources.push_back(source);
	}
	iplSimulatorCommit(global_state.gap_sim);
}

void SteamAudioServer::release_gap_probe() {
	for (auto &source : gap_sources) {
		iplSourceRemove(source, global_state.gap_sim);
		iplSourceRelease(&source);
	}
	gap_sources.clear();
	iplSimulatorRelease(&global_state.gap_sim);
}

// Which of the points a line from here reaches.
void SteamAudioServer::see_points(const IPLVector3 &from, const IPLVector3 *points, int count, bool *seen) {
	for (int i = 0; i < kGapTo; i++) {
		IPLSimulationInputs inputs{};
		inputs.flags = IPL_SIMULATIONFLAGS_DIRECT;
		inputs.directFlags = i < count ? IPL_DIRECTSIMULATIONFLAGS_OCCLUSION : static_cast<IPLDirectSimulationFlags>(0);
		inputs.occlusionType = IPL_OCCLUSIONTYPE_RAYCAST;
		inputs.source.origin = i < count ? points[i] : from;
		iplSourceSetInputs(gap_sources[size_t(i)], IPL_SIMULATIONFLAGS_DIRECT, &inputs);
	}
	IPLSimulationSharedInputs shared{};
	shared.listener.origin = from;
	iplSimulatorSetSharedInputs(global_state.gap_sim, IPL_SIMULATIONFLAGS_DIRECT, &shared);
	iplSimulatorRunDirect(global_state.gap_sim);
	for (int i = 0; i < count; i++) {
		IPLSimulationOutputs out{};
		iplSourceGetOutputs(gap_sources[size_t(i)], IPL_SIMULATIONFLAGS_DIRECT, &out);
		seen[i] = out.direct.occlusion >= 0.5f;
	}
}

float SteamAudioServer::gap_between(const IPLVector3 &a, const IPLVector3 &b, const GapShape &shape) {
	IPLVector3 near_points[kGapFrom], far_points[kGapTo];
	bool near_free[kGapFrom], far_free[kGapTo], clear[kGapTo];
	for (int i = 0; i < kGapFrom; i++) {
		near_points[i] = plus(a, ball_point(i, kGapFrom), kGapRadius);
	}
	for (int i = 0; i < kGapTo; i++) {
		far_points[i] = plus(b, ball_point(i, kGapTo), kGapRadius);
	}
	see_points(a, near_points, kGapFrom, near_free);
	see_points(b, far_points, kGapTo, far_free);
	near_free[0] = far_free[0] = true;
	int open = 0, shut = 0;
	for (int i = 0; i < kGapFrom; i++) {
		if (!near_free[i]) {
			continue;
		}
		see_points(near_points[i], far_points, kGapTo, clear);
		for (int j = 0; j < kGapTo; j++) {
			if (!far_free[j]) {
				continue;
			}
			if (clear[j]) {
				open++;
			} else if (shape.is_hit(near_points[i], far_points[j])) {
				shut++;
			}
		}
	}
	return open + shut > 0 ? float(open) / float(open + shut) : 1.0f;
}

// The point of a segment nearest to the box's centre, and whether the box comes close enough to matter.
static bool passes(const IPLVector3 &from, const IPLVector3 &dir, float length, const IPLVector3 &low, const IPLVector3 &high, float &t) {
	const IPLVector3 centre{ (low.x + high.x) * 0.5f, (low.y + high.y) * 0.5f, (low.z + high.z) * 0.5f };
	t = std::clamp(dot(plus(centre, from, -1.0f), dir), 0.0f, length);
	const IPLVector3 p = plus(from, dir, t);
	const IPLVector3 off{ p.x - std::clamp(p.x, low.x, high.x), p.y - std::clamp(p.y, low.y, high.y), p.z - std::clamp(p.z, low.z, high.z) };
	return dot(off, off) < kGapRadius * kGapRadius;
}

static float direction_of(const IPLVector3 &from, const IPLVector3 &to, IPLVector3 &dir) {
	const IPLVector3 way = plus(to, from, -1.0f);
	const float length = std::sqrt(dot(way, way));
	dir = length > 1e-3f ? plus(IPLVector3{}, way, 1.0f / length) : IPLVector3{};
	return length;
}

float SteamAudioServer::openness_between(const IPLVector3 &from, const IPLVector3 &to) {
	if (gap_sources.size() != size_t(kGapTo)) {
		return 1.0f;
	}
	IPLVector3 dir;
	const float length = direction_of(from, to, dir);
	float open = 1.0f, t;
	for (const GapShape &shape : gap_shapes) {
		if (!shape.world.empty() && passes(from, dir, length, shape.low, shape.high, t)) {
			open *= gap_between(plus(from, dir, std::max(0.0f, t - kGapReach)), plus(from, dir, std::min(length, t + kGapReach)), shape);
			stat_gaps_measured.fetch_add(1);
		}
	}
	return open;
}

// Remembered until something moves near the segment, so what this costs does not grow with the level,
// only with the doors in motion.
float SteamAudioServer::segment_openness(const IPLVector3 &from, const IPLVector3 &to) {
	const GapKey key{ { from.x, from.y, from.z, to.x, to.y, to.z } };
	const auto known = gap_known.find(key);
	if (known != gap_known.end()) {
		return known->second;
	}
	if (gap_known.size() >= kGapMaxKnown) {
		gap_known.clear();
	}
	const float open = openness_between(from, to);
	gap_known.emplace(key, open);
	return open;
}

void SteamAudioServer::forget_gaps_near(const GapShape &shape) {
	for (auto it = gap_known.begin(); it != gap_known.end();) {
		const float *k = it->first.at;
		const IPLVector3 from{ k[0], k[1], k[2] };
		IPLVector3 dir;
		const float length = direction_of(from, IPLVector3{ k[3], k[4], k[5] }, dir);
		float t;
		it = passes(from, dir, length, shape.low, shape.high, t) ? gap_known.erase(it) : std::next(it);
	}
}

// Worker, or worker idle.
void SteamAudioServer::place_gap_shape(IPLInstancedMesh mesh, const IPLMatrix4x4 &to_world) {
	for (GapShape &shape : gap_shapes) {
		if (shape.mesh == mesh) {
			forget_gaps_near(shape);
			shape.place(to_world);
			forget_gaps_near(shape);
		}
	}
}

void IPLCALL SteamAudioServer::on_path_segment(IPLVector3 from, IPLVector3 to, IPLbool occluded, void *server) {
	static_cast<SteamAudioServer *>(server)->path_trace.push_back({ from, to, occluded == IPL_TRUE });
}

// Steam Audio asks for this once per route, after it has named all of a source's segments.
float IPLCALL SteamAudioServer::on_path_distance(float distance, void *data) {
	PathJob *job = static_cast<PathJob *>(data);
	if (!job->traced) {
		job->traced = true;
		const auto from = std::chrono::steady_clock::now();
		self->read_routes(*job);
		self->gap_ms_now += ms_since(from);
	}
	const float gain = 1.0f / std::max(distance, job->min_distance);
	// Both come in the same order, so each named route is met once.
	for (size_t i = job->next_route; i < job->routes.size(); i++) {
		if (std::fabs(job->routes[i].length - distance) < kSameLength) {
			job->next_route = i + 1;
			return gain * job->routes[i].gain;
		}
	}
	// Not named: straight to the listener, or both next to one probe.
	IPLVector3 dir;
	if (distance < kSameLength || std::fabs(direction_of(self->path_listener, job->at, dir) - distance) < kSameLength) {
		return gain;
	}
	// A blocked one, or what the search found instead.
	job->blocked = true;
	return job->search ? gain * job->usual_gain : 0.0f;
}

// A route is named from the listener's end to the source's; one that turned out blocked stops there
// and is not used. The share of an opening is one of energy.
void SteamAudioServer::read_routes(PathJob &job) {
	float sum = 0.0f;
	for (size_t i = 0; i < path_trace.size();) {
		float open = 1.0f, length = 0.0f;
		bool blocked = false;
		size_t next = i;
		do {
			const PathSegment &segment = path_trace[next];
			blocked = segment.occluded;
			if (!blocked) {
				IPLVector3 dir;
				open *= segment_openness(segment.from, segment.to);
				length += direction_of(segment.from, segment.to, dir);
			}
			next++;
		} while (!blocked && next < path_trace.size() && same(path_trace[next].to, path_trace[next - 1].from));
		if (!blocked) {
			job.routes.push_back({ length, std::sqrt(open) });
			sum += job.routes.back().gain;
		}
		i = next;
	}
	path_trace.clear();
	if (!job.routes.empty()) {
		job.usual_gain = sum / float(job.routes.size());
	}
}

// Worker, after a pathing pass. Where every baked route is blocked and another was found, its last gap
// lies where the sound comes from.
void SteamAudioServer::measure_detours() {
	const auto from = std::chrono::steady_clock::now();
	for (PathJob &job : path_jobs) {
		if (!job.search || !job.blocked || !job.routes.empty()) {
			continue;
		}
		IPLSimulationOutputs outputs{};
		iplSourceGetOutputs(job.source, IPL_SIMULATIONFLAGS_PATHING, &outputs);
		const float *sh = outputs.pathing.shCoeffs;
		const float size = sh != nullptr && outputs.pathing.order > 0 ? std::sqrt(sh[1] * sh[1] + sh[2] * sh[2] + sh[3] * sh[3]) : 0.0f;
		if (size > 1e-6f) {
			const float far = std::min(kGapMaxSearch, 0.28209479f / std::max(sh[0], 1e-3f));
			job.detour_gain = std::sqrt(openness_between(path_listener, plus(path_listener, IPLVector3{ -sh[1] / size, sh[2] / size, -sh[3] / size }, far)));
		}
	}
	stat_gap_ms.store(gap_ms_now + ms_since(from));
	int searches = 0;
	for (const PathJob &job : path_jobs) {
		searches += int(job.search);
	}
	stat_path_searches.store(searches);
	gap_ms_now = 0.0f;
}
