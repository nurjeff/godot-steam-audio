#include "geometry.hpp"
#include "geometry_common.hpp"
#include "godot_cpp/classes/collision_shape3d.hpp"
#include "godot_cpp/classes/engine.hpp"
#include "godot_cpp/classes/mesh_instance3d.hpp"
#include "godot_cpp/variant/array.hpp"
#include "godot_cpp/variant/utility_functions.hpp"
#include "phonon.h"
#include "server.hpp"

void SteamAudioGeometry::_bind_methods() {
	ClassDB::bind_method(D_METHOD("get_material"), &SteamAudioGeometry::get_material);
	ClassDB::bind_method(D_METHOD("set_material", "p_material"), &SteamAudioGeometry::set_material);
	ClassDB::bind_method(D_METHOD("is_disabled"), &SteamAudioGeometry::is_disabled);
	ClassDB::bind_method(D_METHOD("set_disabled", "p_disabled"), &SteamAudioGeometry::set_disabled);
	ClassDB::bind_method(D_METHOD("recalculate"), &SteamAudioGeometry::recalculate);
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "disabled"), "set_disabled", "is_disabled");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "material", PROPERTY_HINT_RESOURCE_TYPE, "SteamAudioMaterial"), "set_material", "get_material");
}

SteamAudioGeometry::SteamAudioGeometry() {
	created.store(false);
	registered.store(false);
}

SteamAudioGeometry::~SteamAudioGeometry() {
	if (Engine::get_singleton()->is_editor_hint()) {
		return;
	}

	unregister_geometry();
	destroy_geometry();
}

void SteamAudioGeometry::ready_internal() {
	if (Engine::get_singleton()->is_editor_hint()) {
		return;
	}

	// Back in the tree with its meshes made: only they go back in.
	if (!created.load() && SteamAudioServer::get_singleton()->queue_geometry(this, [this] { enter_scene(); })) {
		return;
	}
	enter_scene();
}

// Embree traces a mesh from the moment it is made, before the scene knows its material: one that
// was made but not added, as for a disabled geometry, corrupted the heap.
void SteamAudioGeometry::enter_scene() {
	if (disabled) {
		return;
	}
	create_geometry();
	register_geometry();
}

void SteamAudioGeometry::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE:
			ready_internal();
			break;
		case NOTIFICATION_EXIT_TREE:
			if (!Engine::get_singleton()->is_editor_hint()) {
				SteamAudioServer::get_singleton()->forget_geometry(this);
			}
			unregister_geometry();
			break;
	}
}

void SteamAudioGeometry::set_disabled(bool p_disabled) {
	if (disabled == p_disabled) {
		return;
	}

	disabled = p_disabled;
	if (disabled) {
		unregister_geometry();
	} else if (is_inside_tree()) {
		ready_internal();
	}
}

void SteamAudioGeometry::recalculate() {
	unregister_geometry();
	destroy_geometry();
	if (is_inside_tree()) {
		ready_internal();
	}
}

void SteamAudioGeometry::create_geometry() {
	if (created.load()) {
		return;
	}

	// Entering the tree is what brings Steam Audio up, so this is where it can fail.
	auto gs = SteamAudioServer::get_singleton()->get_global_state();
	if (gs == nullptr) {
		return;
	}
	created.store(true);
	print = GeometryPrint();
	SteamAudioServer::get_singleton()->before_mesh_create();

	if (Object::cast_to<MeshInstance3D>(get_parent())) {
		meshes = create_meshes_from_mesh_inst_3d(Object::cast_to<MeshInstance3D>(get_parent()), gs->scene, mat, false, &print);
	} else if (Object::cast_to<CollisionShape3D>(get_parent())) {
		meshes = create_meshes_from_coll_inst_3d(Object::cast_to<CollisionShape3D>(get_parent()), gs->scene, mat, false, &print);
	} else {
		UtilityFunctions::push_error("The parent of SteamAudioGeometry must be a MeshInstance3D or a CollisionShape3D.");
		return;
	}
}

void SteamAudioGeometry::destroy_geometry() {
	if (!created.load()) {
		return;
	}

	created.store(false);

	for (auto &mesh : meshes) {
		SteamAudioServer::get_singleton()->release_static_mesh(mesh);
	}
	meshes.clear();
}

void SteamAudioGeometry::register_geometry() {
	if (registered.load() || !created.load()) {
		return;
	}

	registered.store(true);
	SteamAudioServer::get_singleton()->add_geometry_print(&print);

	for (auto mesh : meshes) {
		SteamAudioServer::get_singleton()->add_static_mesh(mesh);
	}
}

void SteamAudioGeometry::unregister_geometry() {
	if (!registered.load()) {
		return;
	}

	registered.store(false);
	SteamAudioServer::get_singleton()->remove_geometry_print(&print);

	for (auto ipl_mesh : meshes) {
		SteamAudioServer::get_singleton()->remove_static_mesh(ipl_mesh);
	}
}

PackedStringArray SteamAudioGeometry::_get_configuration_warnings() const {
	PackedStringArray res;
	if (!Object::cast_to<MeshInstance3D>(get_parent()) && !Object::cast_to<CollisionShape3D>(get_parent())) {
		res.push_back("The parent of SteamAudioGeometry must be a MeshInstance3D or a CollisionShape3D.");
	}
	return res;
}

Ref<SteamAudioMaterial> SteamAudioGeometry::get_material() { return mat; }
void SteamAudioGeometry::set_material(Ref<SteamAudioMaterial> p_material) {
	mat = p_material;
	if (created.load() && !Engine::get_singleton()->is_editor_hint()) {
		recalculate();
	}
}
