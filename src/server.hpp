#ifndef STEAM_AUDIO_SERVER_H
#define STEAM_AUDIO_SERVER_H

#include "godot_cpp/classes/object.hpp"
#include "godot_cpp/classes/thread.hpp"
#include "config.hpp"
#include "listener.hpp"
#include "steam_audio.hpp"
#include <functional>
#include <unordered_map>
#include <algorithm>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <unordered_set>

using namespace godot;

class SteamAudioProbeBatch;
struct GeometryPrint;

// A path segment, both ends.
struct GapKey {
	float at[6];
	bool operator==(const GapKey &other) const { return std::equal(at, at + 6, other.at); }
};
struct GapKeyHash {
	size_t operator()(const GapKey &key) const {
		size_t hash = 0;
		for (float value : key.at) {
			hash = hash * 31 + std::hash<float>()(value);
		}
		return hash;
	}
};

// Geometry that moves, as rays see it from outside Steam Audio.
struct GapShape {
	IPLInstancedMesh mesh;
	std::vector<IPLVector3> corners;
	std::vector<IPLVector3> world = {};
	IPLVector3 low = {}, high = {};
	void place(const IPLMatrix4x4 &to_world);
	bool is_hit(const IPLVector3 &from, const IPLVector3 &to) const;
};

class SteamAudioServer : public Object {
	GDCLASS(SteamAudioServer, Object)

private:
	static SteamAudioServer *self;
	GlobalSteamAudioState global_state{};
	std::vector<LocalSteamAudioState *> local_states;

	std::atomic<bool> is_global_state_init;
	// Set once initialization has failed, so it is reported once instead of retried every frame.
	std::atomic<bool> init_failed{ false };
	std::atomic<bool> is_refl_thread_processing;
	std::atomic<bool> is_running;
	// Set when the scene or the simulator needs a commit; both are flushed from tick(), which
	// is the only place where the reflection simulation is known to be parked.
	std::atomic<bool> scene_needs_commit;
	std::atomic<bool> sim_needs_commit;
	std::mutex init_mux;
	std::mutex refl_mux;
	std::mutex tick_mux;
	std::mutex scene_mux;
	// Held by whoever traces or rebuilds the scene outside a worker pass: the game thread's own rays, the worker's rebuild.
	std::mutex scene_trace_mux;
	std::condition_variable cv;
	std::condition_variable refl_done_cv;
	bool has_warned_no_config = false;
	bool has_warned_no_listener = false;

	// Latest pending transform per dynamic mesh. Applying these touches the scene, so they are
	// queued on the game thread and flushed in tick() instead of being applied immediately.
	std::vector<std::pair<IPLInstancedMesh, IPLMatrix4x4>> pending_dynamic_transforms;
	std::vector<IPLSource> pending_sources_to_add;
	// Sources for the direct simulator, added at the start of the next tick whatever the worker does.
	std::vector<std::pair<IPLSource, LocalSteamAudioState *>> pending_direct_sources;
	void flush_direct_sources();
	// Reflection sources and effects exist only for sources that hold or recently held a slot.
	bool release_idle_reflections(uint64_t now);
	std::vector<LocalSteamAudioState *> idle_reflections;
	bool create_reflection_resources(LocalSteamAudioState *ls, IPLReflectionEffectType type, bool &added);
	void release_reflection_resources(LocalSteamAudioState *ls);
	void take_reflection_effect(LocalSteamAudioState *ls);
	// A reflection source and its effect take about a millisecond to make, which the game thread paid
	// for every sound new to a slot. The worker makes them ahead, and what a source gives up is reused.
	struct SpareSource {
		IPLSource source;
		bool added;
	};
	std::mutex spare_mux;
	std::vector<SpareSource> spare_refl_sources;
	std::vector<SpareSource> spare_leak_sources;
	std::vector<std::pair<IPLReflectionEffectType, IPLReflectionEffect>> spare_effects;
	IPLReflectionEffect create_reflection_effect(IPLReflectionEffectType type);
	void refill_spares();
	void release_spares();
	IPLSource take_source(IPLSimulator sim, std::vector<SpareSource> &spares, bool &added);
	void recycle_source(IPLSimulator sim, std::vector<SpareSource> &spares, IPLSource &source);
	void recycle_effect(IPLReflectionEffect &effect, IPLReflectionEffectType type);
	void swap_reflection_effect(LocalSteamAudioState *ls, IPLReflectionEffectType type);
	std::vector<std::pair<float, LocalSteamAudioState *>> path_candidates;
	// See gap.cpp. The jobs hold no pointer to a player's state, which may go while the worker runs.
	struct PathSegment {
		IPLVector3 from, to;
		bool occluded;
	};
	struct PathRoute {
		float length;
		float gain;
	};
	struct PathJob {
		IPLSource source;
		IPLVector3 at;
		float min_distance;
		// Whether Steam Audio may look for another way around a blocked route.
		bool search;
		bool blocked = false;
		bool traced = false;
		size_t next_route = 0;
		std::vector<PathRoute> routes = {};
		float usual_gain = 1.0f;
		float detour_gain = 1.0f;
	};
	std::vector<PathJob> path_jobs;
	std::vector<LocalSteamAudioState *> path_searchers;
	std::vector<PathSegment> path_trace;
	std::unordered_map<GapKey, float, GapKeyHash> gap_known;
	std::atomic<uint32_t> stat_gaps_measured{ 0 };
	float gap_ms_now = 0.0f;
	std::atomic<int> stat_path_searches{ 0 };
	float search_account_ms = 0.0f;
	float search_cost_ms = 0.0f;
	void pick_path_searchers(size_t room);
	void forget_gaps_near(const GapShape &shape);
	std::vector<GapShape> gap_shapes;
	std::vector<IPLSource> gap_sources;
	IPLVector3 path_listener{};
	void create_gap_probe(const IPLSceneSettings &scene_cfg);
	void release_gap_probe();
	void see_points(const IPLVector3 &from, const IPLVector3 *points, int count, bool *seen);
	float gap_between(const IPLVector3 &a, const IPLVector3 &b, const GapShape &shape);
	float segment_openness(const IPLVector3 &from, const IPLVector3 &to);
	float openness_between(const IPLVector3 &from, const IPLVector3 &to);
	void read_routes(PathJob &job);
	void measure_detours();
	void place_gap_shape(IPLInstancedMesh mesh, const IPLMatrix4x4 &to_world);
	static void IPLCALL on_path_segment(IPLVector3 from, IPLVector3 to, IPLbool occluded, void *server);
	static float IPLCALL on_path_distance(float distance, void *data);
	std::atomic<int> stat_refl_resources{ 0 }, stat_conv_effects{ 0 }, stat_virtual_voices{ 0 };
	std::vector<std::pair<float, LocalSteamAudioState *>> voice_candidates;
	void assign_voices();
	std::vector<SteamAudioProbeBatch *> probe_batches;
	std::vector<SteamAudioProbeBatch *> pending_probe_batches;

	void flush_probe_batches();
	void flush_scene_changes();
	void commit_moved_geometry();
	// The worker's side of a tick, all game thread with the worker idle.
	static IPLDistanceAttenuationModel distance_model(const LocalSteamAudioState *ls);
	static IPLSimulationInputs reflection_inputs(const LocalSteamAudioState *ls);
	IPLReflectionEffect make_reflection_effect(IPLReflectionEffectType type);
	std::vector<LocalSteamAudioState *> leak_chosen;
	void harvest_reflections();
	void harvest_pathing();
	int set_reflection_inputs();
	int set_pathing_inputs();
	std::vector<std::pair<float, LocalSteamAudioState *>> refl_candidates;
	// Reverb through partitions (see GlobalSteamAudioState::leak_sim). The scout's sources sit along
	// rays from the listener; scout() reads them back into the ear beyond the best partition.
	std::vector<IPLSource> scout_sources;
	uint64_t scout_at = 0;
	bool scout_pending = false;
	bool proxy_active = false;
	IPLVector3 proxy_pos{};
	float proxy_eq[IPL_NUM_BANDS] = {};
	float proxy_coverage = 0.0f;
	// The ear moves to another space in silence, as a shut-in source's reverb does (ear_epoch).
	uint64_t proxy_mute_since = 0;
	int proxy_epoch = 0;
	int leak_input_epoch = 0;
	int leak_output_epoch = 0;
	void update_leak_mute() { global_state.leak_mute.store(proxy_mute_since != 0 || leak_output_epoch != proxy_epoch); }
	void create_scout();
	void place_scout(const IPLVector3 &origin);
	void read_scout(const IPLVector3 &origin, uint64_t now);
	bool ear_is_open(const IPLVector3 &ear, int min_open);
	void check_source_ears(const IPLVector3 &listener_pos, uint64_t now);
	bool find_source_ear(LocalSteamAudioState *ls, const IPLVector3 &listener_pos, IPLVector3 &ear, float *through, bool keep);
	void switch_source_ear(LocalSteamAudioState *ls, uint64_t now);
	std::vector<std::pair<uint64_t, LocalSteamAudioState *>> ear_queue;
	std::vector<std::pair<float, LocalSteamAudioState *>> leak_ranked;
	int set_leak_inputs(uint64_t now);
	void scout(const IPLVector3 &origin);
	bool create_leak_resources(LocalSteamAudioState *ls, IPLReflectionEffectType type, bool &added);
	void release_leak_resources(LocalSteamAudioState *ls);
	void take_leak_effects(LocalSteamAudioState *ls);
	bool worker_runs_leak = false;
	uint64_t leak_last_run = 0;
	std::atomic<float> stat_leak_ms{ 0.0f };
	std::atomic<int> stat_leak_srcs{ 0 };
	// What the worker runs on its next pass. Written under refl_mux before it is woken.
	bool worker_runs_reflections = false;
	bool worker_runs_pathing = false;
	// Steam Audio keeps a source's last paths when the source or the listener sees no probe
	// (simulatePathing ignores findPaths' false), so an ear shut in a closet kept hearing the
	// route that was open a moment ago. The listener handed to pathing moves a millimetre every
	// pass, which changes any real result; one that comes back bit for bit the same was not
	// simulated, and counts as no route. pathing_passes counts passes the worker ran.
	std::atomic<uint32_t> pathing_passes{ 0 };
	uint32_t harvested_passes = 0;
	bool listener_nudge = false;
	void mark_refl_idle();

	// meshes to add to the global state scene after it's initialized.
	int num_static_meshes = 0;
	std::vector<IPLStaticMesh> static_meshes_to_add;
	// Instanced meshes currently in the scene, so a bake can leave them out.
	std::vector<IPLInstancedMesh> dynamic_meshes;
	std::vector<IPLStaticMesh> kept_static_meshes;
	std::vector<IPLStaticMesh> dropped_static_meshes;
	std::vector<IPLInstancedMesh> dropped_instanced_meshes;
	struct MeshChange {
		IPLStaticMesh fixed;
		IPLInstancedMesh moving;
		bool added;
		std::vector<IPLVector3> corners = {};
		IPLMatrix4x4 to_world = {};
	};
	std::vector<MeshChange> pending_mesh_changes;
	std::vector<std::pair<const void *, std::function<void()>>> pending_geometry;
	void queue_mesh_change(const MeshChange &change);
	void apply_mesh_change(const MeshChange &change);
	// Sources of players that are gone, waiting for the worker to finish its pass.
	struct DroppedSource {
		IPLSource source;
		IPLSimulator sim;
	};
	std::vector<DroppedSource> dropped_sources;
	void release_dropped_sources();
	std::unordered_set<const GeometryPrint *> geometry_prints;
	std::vector<IPLInstancedMesh> kept_instanced_meshes;
	bool dynamic_geometry_hidden = false;

	// One listener per process: Steam Audio simulates relative to a single point, and a split
	// screen would need a simulation per view.
	SteamAudioListener *listener = nullptr;

	void release_global_state();
	void start_refl_sim();
	void run_refl_sim();
	Ref<Thread> refl_thread;
	// For get_stats(): the last duration of each piece in milliseconds, written by the thread doing it.
	std::atomic<float> stat_tick_ms{ 0.0f }, stat_direct_ms{ 0.0f }, stat_pathing_ms{ 0.0f }, stat_refl_ms{ 0.0f }, stat_commit_ms{ 0.0f }, stat_gap_ms{ 0.0f };
	std::atomic<int> stat_direct_srcs{ 0 }, stat_path_srcs{ 0 }, stat_refl_srcs{ 0 }, stat_refl_passes{ 0 }, stat_refl_candidates{ 0 };
	std::atomic<float> stat_source_init_ms{ 0.0f };
	// Audio thread: total time spent rendering playbacks, for its load over any interval.
	std::atomic<uint64_t> stat_mix_ns{ 0 };

protected:
	static void _bind_methods();

public:
	SteamAudioServer();
	~SteamAudioServer();

	static SteamAudioServer *get_singleton();
	GlobalSteamAudioState *get_global_state(bool should_init = true);
	// Init failed: players fall back to Godot's own 3D audio.
	bool is_unavailable() const { return init_failed.load(); }
	void note_mix_ns(uint64_t ns) { stat_mix_ns.fetch_add(ns); }

	void add_listener(SteamAudioListener *listener);
	void add_local_state(LocalSteamAudioState *ls);
	void remove_local_state(LocalSteamAudioState *ls);
	void add_static_mesh(IPLStaticMesh mesh);
	void remove_static_mesh(IPLStaticMesh mesh);
	// Its triangles, three corners each in its own space, tell how far it stands open.
	void add_dynamic_mesh(IPLInstancedMesh mesh, const std::vector<IPLVector3> &corners, const IPLMatrix4x4 &to_world);
	void remove_dynamic_mesh(IPLInstancedMesh mesh);
	void update_dynamic_mesh_transform(IPLInstancedMesh mesh, const IPLMatrix4x4 &transform);
	void add_source(IPLSource source);
	void add_direct_source(IPLSource source, LocalSteamAudioState *ls);
	void remove_direct_source(IPLSource source);
	// Everything a player's local state holds in the simulators and the lazily made reflection
	// resources. Called by the player's destructor, after remove_local_state.
	void release_source_state(LocalSteamAudioState *ls);
	void add_probe_batch(SteamAudioProbeBatch *batch);
	void remove_probe_batch(SteamAudioProbeBatch *batch);
	// Bakes or loads a batch with the reflection simulation parked, then re-arms the simulator.
	bool rebuild_probe_batch(SteamAudioProbeBatch *batch, const String &path);
	// Takes moving geometry out of the scene, or puts it back. Baked data describes the level,
	// not where a door happened to be when the bake ran. Safe window only.
	void set_dynamic_geometry_present(bool present);
	// The batch sources use for pathing. One batch per level is the usual setup.
	IPLProbeBatch get_pathing_probes() const;
	int get_static_mesh_count() const { return num_static_meshes; }
	void add_geometry_print(const GeometryPrint *print) { geometry_prints.insert(print); }
	void remove_geometry_print(const GeometryPrint *print) { geometry_prints.erase(print); }
	// All static geometry in the scene as one: its bounds, and a hash that changes with any of it.
	GeometryPrint get_level_print() const;
	// Steam Audio's Embree scene frees a mesh's geometry ID without detaching the geometry
	// (embree_static_mesh.cpp, embree_instanced_mesh.cpp: no rtcDetachGeometry anywhere), so the
	// next mesh handed that ID is refused by Embree and never enters the scene. After Boot's
	// warm-up world the world played in was acoustically empty. Under Embree meshes are therefore
	// kept until the scene itself goes; they are already removed, so they trace nothing.
	void release_static_mesh(IPLStaticMesh &mesh);
	// Under Embree, creating a mesh attaches it to the live scene there and then (not on add), so
	// it must not overlap a pass: a closet spawned mid-game was attached while the worker traced
	// and never made it in. Game thread, like tick(), so the worker stays idle until the next one.
	// Entering a running game, geometry is created at the next gap instead (true: it was queued).
	bool queue_geometry(const void *owner, std::function<void()> create);
	void forget_geometry(const void *owner);
	void before_mesh_create() {
		if (SteamAudioConfig::scene_type == IPL_SCENETYPE_EMBREE && is_global_state_init.load()) {
			wait_for_refl_idle();
		}
	}
	void release_instanced_mesh(IPLInstancedMesh &mesh);

	// Blocks until the reflection simulation is not running. Steam Audio forbids committing
	// scene or simulator changes concurrently with a simulation, so anything that mutates
	// either must call this first. Game thread only: the simulation is started exclusively by
	// tick() on that same thread, so once this returns the caller owns the window.
	void wait_for_refl_idle();

	// Writes the committed acoustic scene to an OBJ (plus a sibling MTL) so you can open it in
	// a modelling tool and see what Steam Audio actually got. Runtime only.
	bool save_scene_obj(const String &path);

	void tick();
	Dictionary get_stats() const;
	// The slowest setup of a source's effects so far; it runs on whichever thread mixes it first.
	void note_source_init(float ms) {
		float seen = stat_source_init_ms.load();
		while (ms > seen && !stat_source_init_ms.compare_exchange_weak(seen, ms)) {
		}
	}
};

#endif // STEAM_AUDIO_SERVER_H
