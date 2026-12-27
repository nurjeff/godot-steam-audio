#ifndef STEAM_AUDIO_GEOMETRY_COMMON_H
#define STEAM_AUDIO_GEOMETRY_COMMON_H

#include "godot_cpp/classes/box_shape3d.hpp"
#include "godot_cpp/classes/capsule_mesh.hpp"
#include "godot_cpp/classes/capsule_shape3d.hpp"
#include "godot_cpp/classes/collision_shape3d.hpp"
#include "godot_cpp/classes/concave_polygon_shape3d.hpp"
#include "godot_cpp/classes/cylinder_mesh.hpp"
#include "godot_cpp/classes/cylinder_shape3d.hpp"
#include "godot_cpp/classes/mesh.hpp"
#include "godot_cpp/classes/mesh_instance3d.hpp"
#include "godot_cpp/classes/sphere_mesh.hpp"
#include "godot_cpp/classes/sphere_shape3d.hpp"
#include "material.hpp"
#include "phonon.h"
#include "steam_audio.hpp"
#include <cmath>
#include <vector>
using namespace godot;

// Where some geometry is and a hash of its shape and material, to tell whether baked data still fits the level.
struct GeometryPrint {
	uint64_t hash = 0;
	AABB bounds;
	bool empty = true;
	// Collects the triangles too, three corners each, if set.
	std::vector<IPLVector3> *corners = nullptr;

	void add(const std::vector<IPLVector3> &verts, const std::vector<IPLTriangle> &tris, const IPLMaterial &material) {
		uint64_t h = 14695981039346656037ull;
		auto mix = [&h](int64_t value) { h = (h ^ uint64_t(value)) * 1099511628211ull; };
		for (const IPLVector3 &v : verts) {
			// To the millimetre, so float noise is no change.
			mix(std::llround(v.x * 1000.0f));
			mix(std::llround(v.y * 1000.0f));
			mix(std::llround(v.z * 1000.0f));
			const Vector3 point(v.x, v.y, v.z);
			if (empty) {
				bounds = AABB(point, Vector3());
				empty = false;
			} else {
				bounds.expand_to(point);
			}
		}
		for (const IPLTriangle &t : tris) {
			mix(t.indices[0]);
			mix(t.indices[1]);
			mix(t.indices[2]);
		}
		for (int i = 0; i < IPL_NUM_BANDS; i++) {
			mix(std::llround(material.absorption[i] * 1000.0f));
			mix(std::llround(material.transmission[i] * 10000.0f));
		}
		mix(std::llround(material.scattering * 1000.0f));
		// A sum, so the order geometry enters the tree in does not matter.
		hash += h;
		if (corners != nullptr) {
			for (const IPLTriangle &t : tris) {
				for (int index : t.indices) {
					corners->push_back(verts[size_t(index)]);
				}
			}
		}
	}
};

// Triangles wind counter-clockwise seen from outside, the opposite of Godot's.
inline IPLStaticMesh ipl_mesh_from(std::vector<IPLVector3> &verts, std::vector<IPLTriangle> &tris, IPLScene scene, IPLMaterial material, GeometryPrint *print) {
	if (print != nullptr) {
		print->add(verts, tris, material);
	}
	std::vector<IPLint32> mat_indices(tris.size(), 0);
	IPLMaterial mats[1] = { material };
	IPLStaticMeshSettings static_mesh_cfg{};
	static_mesh_cfg.numVertices = int(verts.size());
	static_mesh_cfg.numTriangles = int(tris.size());
	static_mesh_cfg.numMaterials = 1;
	static_mesh_cfg.vertices = verts.data();
	static_mesh_cfg.triangles = tris.data();
	static_mesh_cfg.materialIndices = mat_indices.data();
	static_mesh_cfg.materials = mats;

	IPLStaticMesh ipl_mesh;
	handleErr(iplStaticMeshCreate(scene, &static_mesh_cfg, &ipl_mesh));

	return ipl_mesh;
}

// An empty index list means the vertices are laid out as sequential triangles (baked CSG, some ArrayMeshes, collision faces).
inline IPLStaticMesh godot_arrays_to_ipl_mesh(const PackedVector3Array &verts, const PackedInt32Array &tris, IPLScene scene, IPLMaterial material, const Transform3D &trf, GeometryPrint *print) {
	int64_t index_count = tris.is_empty() ? verts.size() : tris.size();
	if (verts.is_empty() || index_count < 3) {
		SteamAudio::log(SteamAudio::log_warn, "Mesh surface has no vertices or triangles, skipping.");
		return IPLStaticMesh{ nullptr };
	}

	std::vector<IPLVector3> ipl_verts(verts.size());
	std::vector<IPLTriangle> ipl_tris(index_count / 3);
	const Vector3 *vert_ptr = verts.ptr();
	const int32_t *tri_ptr = tris.ptr();

	for (int64_t j = 0; j < verts.size(); j++) {
		ipl_verts[j] = ipl_vec3_from(trf.xform(vert_ptr[j]));
	}

	for (int64_t j = 0; j + 2 < index_count; j += 3) {
		ipl_tris[j / 3].indices[0] = tris.is_empty() ? int32_t(j) : tri_ptr[j];
		ipl_tris[j / 3].indices[1] = tris.is_empty() ? int32_t(j + 2) : tri_ptr[j + 2];
		ipl_tris[j / 3].indices[2] = tris.is_empty() ? int32_t(j + 1) : tri_ptr[j + 1];
	}

	return ipl_mesh_from(ipl_verts, ipl_tris, scene, material, print);
}

inline IPLStaticMesh godot_mesh_to_ipl_mesh(Ref<Mesh> mesh, IPLScene scene, IPLMaterial material, Transform3D trf, int surface_idx, GeometryPrint *print) {
	Array dat = mesh->surface_get_arrays(surface_idx);
	PackedVector3Array verts = dat[Mesh::ARRAY_VERTEX];
	PackedInt32Array tris;
	if (dat[Mesh::ARRAY_INDEX].get_type() != Variant::NIL) {
		tris = dat[Mesh::ARRAY_INDEX];
	}
	return godot_arrays_to_ipl_mesh(verts, tris, scene, material, trf, print);
}

// Built directly: a BoxMesh would be uploaded to the renderer and read back, which cost 0.4 ms for each of a level's hundreds of boxes.
inline IPLStaticMesh box_to_ipl_mesh(const Vector3 &size, IPLScene scene, IPLMaterial material, const Transform3D &trf, GeometryPrint *print) {
	static const int32_t faces[12][3] = {
		{ 1, 3, 7 }, { 1, 7, 5 }, { 0, 4, 6 }, { 0, 6, 2 }, { 2, 6, 7 }, { 2, 7, 3 },
		{ 0, 1, 5 }, { 0, 5, 4 }, { 4, 5, 7 }, { 4, 7, 6 }, { 0, 2, 3 }, { 0, 3, 1 }
	};
	Vector3 half = size * 0.5f;
	std::vector<IPLVector3> ipl_verts(8);
	std::vector<IPLTriangle> ipl_tris(12);
	for (int i = 0; i < 8; i++) {
		Vector3 corner((i & 1) ? half.x : -half.x, (i & 2) ? half.y : -half.y, (i & 4) ? half.z : -half.z);
		ipl_verts[i] = ipl_vec3_from(trf.xform(corner));
	}
	for (int i = 0; i < 12; i++) {
		ipl_tris[i].indices[0] = faces[i][0];
		ipl_tris[i].indices[1] = faces[i][1];
		ipl_tris[i].indices[2] = faces[i][2];
	}
	return ipl_mesh_from(ipl_verts, ipl_tris, scene, material, print);
}

inline std::vector<IPLStaticMesh> create_meshes_from_mesh_inst_3d(MeshInstance3D *mesh_inst, IPLScene scene, Ref<SteamAudioMaterial> mat, bool ignore_trf = false, GeometryPrint *print = nullptr) {
	std::vector<IPLStaticMesh> p_meshes;
	Ref<Mesh> mesh = mesh_inst->get_mesh();
	if (mesh.is_null()) {
		SteamAudio::log(SteamAudio::log_error, "MeshInstance3D has no mesh assigned.");
		return p_meshes;
	}

	Transform3D trf;
	if (ignore_trf) {
		trf = Transform3D(Vector3(1, 0, 0), Vector3(0, 1, 0), Vector3(0, 0, 1), Vector3(0, 0, 0));
	} else {
		trf = mesh_inst->get_global_transform();
	}

	IPLMaterial material;
	if (mat == nullptr) {
		// Valve's "generic" preset. Zero here meant a perfect mirror that blocked all sound.
		material = IPLMaterial{ { 0.10f, 0.20f, 0.30f }, 0.05f, { 0.100f, 0.050f, 0.030f } };
	} else {
		material = mat->get_material();
	}

	for (int i = 0; i < mesh->get_surface_count(); i++) {
		auto ipl_mesh = godot_mesh_to_ipl_mesh(mesh, scene, material, trf, i, print);
		if (ipl_mesh != nullptr) {
			p_meshes.push_back(ipl_mesh);
		}
	}

	return p_meshes;
}

inline std::vector<IPLStaticMesh> create_meshes_from_coll_inst_3d(CollisionShape3D *coll_inst, IPLScene scene, Ref<SteamAudioMaterial> mat, bool ignore_trf = false, GeometryPrint *print = nullptr) {
	std::vector<IPLStaticMesh> p_meshes;
	if (coll_inst->get_shape().is_null()) {
		SteamAudio::log(SteamAudio::log_error, "CollisionShape3D has no shape assigned.");
		return p_meshes;
	}
	Transform3D trf;
	if (ignore_trf) {
		trf = Transform3D(Vector3(1, 0, 0), Vector3(0, 1, 0), Vector3(0, 0, 1), Vector3(0, 0, 0));
	} else {
		trf = coll_inst->get_global_transform();
	}

	Ref<Mesh> mesh;

	IPLMaterial material;
	if (mat == nullptr) {
		// Valve's "generic" preset. Zero here meant a perfect mirror that blocked all sound.
		material = IPLMaterial{ { 0.10f, 0.20f, 0.30f }, 0.05f, { 0.100f, 0.050f, 0.030f } };
	} else {
		material = mat->get_material();
	}

	if (Object::cast_to<BoxShape3D>(coll_inst->get_shape().ptr())) {
		Ref<BoxShape3D> shape = coll_inst->get_shape();
		auto ipl_mesh = box_to_ipl_mesh(shape->get_size(), scene, material, trf, print);
		if (ipl_mesh != nullptr) {
			p_meshes.push_back(ipl_mesh);
		}
		return p_meshes;
	} else if (Object::cast_to<CylinderShape3D>(coll_inst->get_shape().ptr())) {
		Ref<CylinderShape3D> shape = coll_inst->get_shape();
		Ref<CylinderMesh> cyl_mesh;
		cyl_mesh.instantiate();
		cyl_mesh->set_radial_segments(4);
		cyl_mesh->set_rings(4);
		cyl_mesh->set_bottom_radius(shape->get_radius());
		cyl_mesh->set_top_radius(shape->get_radius());
		cyl_mesh->set_height(shape->get_height());
		mesh = cyl_mesh;
	} else if (Object::cast_to<CapsuleShape3D>(coll_inst->get_shape().ptr())) {
		Ref<CapsuleShape3D> shape = coll_inst->get_shape();
		Ref<CapsuleMesh> cap_mesh;
		cap_mesh.instantiate();
		cap_mesh->set_radial_segments(4);
		cap_mesh->set_rings(4);
		cap_mesh->set_radius(shape->get_radius());
		cap_mesh->set_height(shape->get_height());
		mesh = cap_mesh;
	} else if (Object::cast_to<SphereShape3D>(coll_inst->get_shape().ptr())) {
		Ref<SphereShape3D> shape = coll_inst->get_shape();
		Ref<SphereMesh> sph_mesh;
		sph_mesh.instantiate();
		sph_mesh->set_radial_segments(4);
		sph_mesh->set_rings(4);
		sph_mesh->set_radius(shape->get_radius());
		sph_mesh->set_height(shape->get_radius() * 2);
		mesh = sph_mesh;
	} else if (Object::cast_to<ConcavePolygonShape3D>(coll_inst->get_shape().ptr())) {
		Ref<ConcavePolygonShape3D> concave = coll_inst->get_shape();
		auto ipl_mesh = godot_arrays_to_ipl_mesh(concave->get_faces(), PackedInt32Array(), scene, material, trf, print);
		if (ipl_mesh != nullptr) {
			p_meshes.push_back(ipl_mesh);
		}
		return p_meshes;
	} else {
		SteamAudio::log(SteamAudio::log_error, "SteamAudioGeometry supports sphere, box, cylinder, capsule and concave polygon shapes. Something else was provided, so this geometry will not do anything.");
		return p_meshes;
	}

	for (int i = 0; i < mesh->get_surface_count(); i++) {
		auto ipl_mesh = godot_mesh_to_ipl_mesh(mesh, scene, material, trf, i, print);
		if (ipl_mesh != nullptr) {
			p_meshes.push_back(ipl_mesh);
		}
	}
	mesh.unref();
	return p_meshes;
}

#endif // STEAM_AUDIO_GEOMETRY_COMMON_H
