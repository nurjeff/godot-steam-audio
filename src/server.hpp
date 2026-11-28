#ifndef STEAM_AUDIO_SERVER_H
#define STEAM_AUDIO_SERVER_H

#include "godot_cpp/classes/object.hpp"
#include "godot_cpp/classes/thread.hpp"
#include "config.hpp"
#include "listener.hpp"
#include "steam_audio.hpp"
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>
#include <atomic>
#include <condition_variable>
#include <mutex>

using namespace godot;

class SteamAudioProbeBatch;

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
	std::atomic<bool> local_states_have_changed;
	// Set when the scene or the simulator needs a commit; both are flushed from tick(), which
	// is the only place where the reflection simulation is known to be parked.
	std::atomic<bool> scene_needs_commit;
	std::atomic<bool> sim_needs_commit;
	std::mutex init_mux;
	std::mutex refl_mux;
	std::mutex tick_mux;
	std::mutex scene_mux;
	std::condition_variable cv;
	std::condition_variable refl_done_cv;
	bool has_warned_no_config = false;
	bool has_warned_no_listener = false;

	// Latest pending transform per dynamic mesh. Applying these touches the scene, so they are
	// queued on the game thread and flushed in tick() instead of being applied immediately.
	std::vector<std::pair<IPLInstancedMesh, IPLMatrix4x4>> pending_dynamic_transforms;
	std::vector<IPLSource> pending_sources_to_add;
	std::vector<SteamAudioProbeBatch *> probe_batches;
	std::vector<SteamAudioProbeBatch *> pending_probe_batches;

	void flush_probe_batches();
	void flush_scene_changes();
	// The worker's side of a tick, all game thread with the worker idle.
	static IPLDistanceAttenuationModel distance_model(const LocalSteamAudioState *ls);
	void harvest_reflections();
	void harvest_pathing();
	int set_reflection_inputs();
	int set_pathing_inputs();
	std::vector<std::pair<float, LocalSteamAudioState *>> refl_candidates;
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
	std::atomic<float> stat_tick_ms{ 0.0f }, stat_direct_ms{ 0.0f }, stat_pathing_ms{ 0.0f }, stat_refl_ms{ 0.0f };
	std::atomic<int> stat_direct_srcs{ 0 }, stat_path_srcs{ 0 }, stat_refl_srcs{ 0 }, stat_refl_passes{ 0 }, stat_refl_candidates{ 0 };
	std::atomic<float> stat_source_init_ms{ 0.0f };

protected:
	static void _bind_methods();

public:
	SteamAudioServer();
	~SteamAudioServer();

	static SteamAudioServer *get_singleton();
	GlobalSteamAudioState *get_global_state(bool should_init = true);
	// Init failed: players fall back to Godot's own 3D audio.
	bool is_unavailable() const { return init_failed.load(); }

	void add_listener(SteamAudioListener *listener);
	void add_local_state(LocalSteamAudioState *ls);
	void remove_local_state(LocalSteamAudioState *ls);
	void add_static_mesh(IPLStaticMesh mesh);
	void remove_static_mesh(IPLStaticMesh mesh);
	void add_dynamic_mesh(IPLInstancedMesh mesh);
	void remove_dynamic_mesh(IPLInstancedMesh mesh);
	void update_dynamic_mesh_transform(IPLInstancedMesh mesh, const IPLMatrix4x4 &transform);
	void add_source(IPLSource source);
	void remove_source(IPLSource source);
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
	// Steam Audio's Embree scene frees a mesh's geometry ID without detaching the geometry
	// (embree_static_mesh.cpp, embree_instanced_mesh.cpp: no rtcDetachGeometry anywhere), so the
	// next mesh handed that ID is refused by Embree and never enters the scene. After Boot's
	// warm-up world the world played in was acoustically empty. Under Embree meshes are therefore
	// kept until the scene itself goes; they are already removed, so they trace nothing.
	void release_static_mesh(IPLStaticMesh &mesh);
	// Under Embree, creating a mesh attaches it to the live scene there and then (not on add), so
	// it must not overlap a pass: a closet spawned mid-game was attached while the worker traced
	// and never made it in. Game thread, like tick(), so the worker stays idle until the next one.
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
