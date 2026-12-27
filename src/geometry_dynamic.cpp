#include "geometry_dynamic.hpp"
#include "geometry_common.hpp"
#include "godot_cpp/classes/collision_shape3d.hpp"
#include "godot_cpp/classes/engine.hpp"
#include "godot_cpp/classes/mesh_instance3d.hpp"
#include "phonon.h"
#include "server.hpp"
#include "server_init.hpp"
#include "steam_audio.hpp"

SteamAudioDynamicGeometry::SteamAudioDynamicGeometry() {}

SteamAudioDynamicGeometry::~SteamAudioDynamicGeometry() {
	if (Engine::get_singleton()->is_editor_hint()) {
		return;
	}

	unregister_geometry();
	destroy_geometry();
}

void SteamAudioDynamicGeometry::_bind_methods() {
	ClassDB::bind_method(D_METHOD("get_material"), &SteamAudioDynamicGeometry::get_material);
	ClassDB::bind_method(D_METHOD("set_material", "p_material"), &SteamAudioDynamicGeometry::set_material);
	ClassDB::bind_method(D_METHOD("recalculate"), &SteamAudioDynamicGeometry::recalculate);

	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "material", PROPERTY_HINT_RESOURCE_TYPE, "SteamAudioMaterial"), "set_material", "get_material");
}

void SteamAudioDynamicGeometry::recalculate() {
	unregister_geometry();
	destroy_geometry();
	if (is_inside_tree()) {
		enter_scene();
	}
}

void SteamAudioDynamicGeometry::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE:
			ready_internal();
			break;
		case NOTIFICATION_EXIT_TREE:
			if (!Engine::get_singleton()->is_editor_hint()) {
				unregister_geometry();
			}
			break;
		case NOTIFICATION_PHYSICS_PROCESS:
			process_internal(get_physics_process_delta_time());
			break;
	}
}

void SteamAudioDynamicGeometry::ready_internal() {
	if (Engine::get_singleton()->is_editor_hint()) {
		return;
	}

	set_physics_process(true);
	enter_scene();
}

void SteamAudioDynamicGeometry::enter_scene() {
	if (is_waiting) {
		return;
	}
	// Back in the tree with its mesh made: only that goes back in.
	if (is_init.load()) {
		if (!registered) {
			registered = true;
			has_last_trf = false;
			SteamAudioServer::get_singleton()->add_dynamic_mesh(mesh, corners, ipl_matrix_from(get_global_transform()));
		}
		return;
	}
	is_waiting = SteamAudioServer::get_singleton()->queue_geometry(this, [this] {
		is_waiting = false;
		create_geometry();
		register_geometry();
	});
	if (!is_waiting) {
		create_geometry();
		register_geometry();
	}
}

void SteamAudioDynamicGeometry::process_internal(double delta) {
	if (!is_init.load()) {
		enter_scene();
		if (!is_init.load()) {
			return; // SteamAudio is not properly initialized yet
		}
	}

	// Geometry that has not moved needs no update, which also lets the server skip its scene
	// commit entirely for a frame where nothing else changed.
	Transform3D trf = get_global_transform();
	if (has_last_trf && trf.is_equal_approx(last_trf)) {
		return;
	}
	last_trf = trf;
	has_last_trf = true;

	// Queued, not applied: touching the scene here would have to wait for the ray tracer.
	SteamAudioServer::get_singleton()->update_dynamic_mesh_transform(mesh, ipl_matrix_from(trf));
}

Ref<SteamAudioMaterial> SteamAudioDynamicGeometry::get_material() { return mat; }
void SteamAudioDynamicGeometry::set_material(Ref<SteamAudioMaterial> p_material) {
	mat = p_material;
	if (is_init.load() && !Engine::get_singleton()->is_editor_hint()) {
		recalculate();
	}
}

PackedStringArray SteamAudioDynamicGeometry::_get_configuration_warnings() const {
	PackedStringArray res;
	if (!Object::cast_to<MeshInstance3D>(get_parent()) && !Object::cast_to<CollisionShape3D>(get_parent())) {
		res.push_back("The parent of SteamAudioGeometry must be a MeshInstance3D or a CollisionShape3D.");
	}
	return res;
}

void SteamAudioDynamicGeometry::create_geometry() {
	auto gs = SteamAudioServer::get_singleton()->get_global_state();
	if (gs == nullptr) {
		return; // not inititalized yet, ret
	}

	IPLSceneSettings sub_scene_cfg = create_scene_cfg(gs->ctx);
	IPLerror err = iplSceneCreate(gs->ctx, &sub_scene_cfg, &sub_scene);
	handleErr(err);

	corners.clear();
	GeometryPrint print;
	print.corners = &corners;
	if (Object::cast_to<MeshInstance3D>(get_parent())) {
		meshes = create_meshes_from_mesh_inst_3d(Object::cast_to<MeshInstance3D>(get_parent()), sub_scene, mat, true, &print);
	} else if (Object::cast_to<CollisionShape3D>(get_parent())) {
		meshes = create_meshes_from_coll_inst_3d(Object::cast_to<CollisionShape3D>(get_parent()), sub_scene, mat, true, &print);
	} else {
		SteamAudio::log(SteamAudio::log_error, "The parent of SteamAudioGeometry must be a MeshInstance3D or a CollisionShape3D.");
		return;
	}

	for (auto m : meshes) {
		iplStaticMeshAdd(m, sub_scene);
	}

	iplSceneCommit(sub_scene);
}

void SteamAudioDynamicGeometry::destroy_geometry() {
	for (auto &m : meshes) {
		iplStaticMeshRelease(&m);
	}
	meshes.clear();

	// The instanced mesh and its sub-scene were never released, which leaked a scene and its
	// acceleration structure per dynamic geometry node. Only touch them while Steam Audio is
	// still alive; at process exit the server may already be gone.
	if (SteamAudioServer::get_singleton()->get_global_state(false) == nullptr) {
		mesh = nullptr;
		sub_scene = nullptr;
		is_init.store(false);
		return;
	}
	if (mesh != nullptr) {
		SteamAudioServer::get_singleton()->release_instanced_mesh(mesh);
		mesh = nullptr;
	}
	if (sub_scene != nullptr) {
		iplSceneRelease(&sub_scene);
		sub_scene = nullptr;
	}
	is_init.store(false);
}

void SteamAudioDynamicGeometry::register_geometry() {
	auto gs = SteamAudioServer::get_singleton()->get_global_state();
	if (gs == nullptr) {
		return; // not inititalized yet, ret
	}

	// The sub-scene holds the mesh in local space, so the instance carries the whole transform.
	// Setting it here as well keeps the first frame from placing the mesh at the origin.
	IPLInstancedMeshSettings mesh_cfg{ sub_scene, ipl_matrix_from(get_global_transform()) };
	SteamAudioServer::get_singleton()->before_mesh_create();
	IPLerror err = iplInstancedMeshCreate(gs->scene, &mesh_cfg, &mesh);
	handleErr(err);

	is_init.store(true);
	registered = true;
	SteamAudioServer::get_singleton()->add_dynamic_mesh(mesh, corners, mesh_cfg.transform);
}

void SteamAudioDynamicGeometry::unregister_geometry() {
	SteamAudioServer::get_singleton()->forget_geometry(this);
	is_waiting = false;
	if (!registered) {
		return;
	}
	registered = false;
	SteamAudioServer::get_singleton()->remove_dynamic_mesh(mesh);
}
