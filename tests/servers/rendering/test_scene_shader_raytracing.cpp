/**************************************************************************/
/*  test_scene_shader_raytracing.cpp                                      */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including  */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "servers/rendering/renderer_rd/forward_clustered/pathtracing_presentation.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_raytracing.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_raytracing.h"
#include "servers/rendering/storage/environment_storage.h"
#include "tests/test_macros.h"

#include <cstddef>

TEST_FORCE_LINK(test_scene_shader_raytracing)

namespace TestSceneShaderRaytracing {

TEST_CASE("[MetalRT] View texture slots keep the default and rebuild independently on cache hits") {
	BindlessBlock::View a;
	BindlessBlock::View b;
	LocalVector<uint32_t> cached;
	cached.push_back(12);
	cached.push_back(3);
	cached.push_back(3);
	a.begin();
	b.begin();
	a.mark(cached);
	CHECK(a.uses(0));
	CHECK(a.uses(3));
	CHECK(a.uses(12));
	CHECK_FALSE(a.uses(11));
	CHECK_FALSE(b.uses(12));
	b.mark(cached);
	a.begin();
	CHECK_FALSE(a.uses(3));
	CHECK(b.uses(12));
	a.mark(cached);
	CHECK(a.uses(12));
	CHECK_FALSE(a.uses(11));
}

TEST_CASE("[MetalRT] Wavefront intersection keeps cutout inputs and arbitrary custom maps") {
	using namespace RendererSceneRenderImplementation;
	RTViewportState view;
	RTMaterialData material;
	material.texture_slots.push_back(2);
	material.texture_slots.push_back(7);
	material.data.albedo_texture_idx = 2;
	view.texture_view.begin();
	view.intersection_view.begin();
	view.mark_material(material);
	CHECK(view.texture_view.uses(2));
	CHECK(view.texture_view.uses(7));
	CHECK_FALSE(view.intersection_view.uses(2));
	CHECK_FALSE(view.intersection_view.uses(7));
	material.data.flags = RT_MAT_FLAG_ALPHA_SCISSOR;
	view.mark_material(material);
	CHECK(view.intersection_view.uses(2));
	CHECK_FALSE(view.intersection_view.uses(7));
	material.data.flags = RT_MAT_FLAG_CUSTOM_SHADER;
	view.mark_material(material);
	CHECK(view.intersection_view.uses(7));
}

using SceneShader = RendererSceneRenderImplementation::SceneShaderRaytracing;

TEST_CASE("[MetalRT] EDITOR_SCENE selects the editor route only when its scene shader is ready") {
	CHECK(SceneShader::select_scene_route(true, false, false) == SceneShader::SceneRoute::RAYTRACING_PIPELINE);
	CHECK(SceneShader::select_scene_route(true, true, false) == SceneShader::SceneRoute::RAYTRACING_PIPELINE);
	CHECK(SceneShader::select_scene_route(false, true, true) == SceneShader::SceneRoute::COMPUTE_RAY_QUERY);
	CHECK(SceneShader::select_scene_route(false, true, false) == SceneShader::SceneRoute::UNAVAILABLE);
	CHECK(SceneShader::select_scene_route(false, false, true) == SceneShader::SceneRoute::UNAVAILABLE);
}

TEST_CASE("[MetalRT] EDITOR_SCENE masks unsupported Metal scene variants") {
	uint32_t flags = SceneShader::rt_flags_pack(
			SceneShader::RT_FLAG_DEBUG_VIS_ENABLED |
					SceneShader::RT_FLAG_DENOISER_GUIDES_ENABLED |
					SceneShader::RT_FLAG_FOG_ENABLED |
					SceneShader::RT_FLAG_SER_ENABLED,
			4, 3);
	uint32_t sanitized = SceneShader::sanitize_compute_rt_flags(flags);
	CHECK((sanitized & SceneShader::RT_FLAG_DEBUG_VIS_ENABLED) == 0);
	CHECK((sanitized & SceneShader::RT_FLAG_DENOISER_GUIDES_ENABLED) != 0);
	CHECK((sanitized & SceneShader::RT_FLAG_FOG_ENABLED) == 0);
	CHECK((sanitized & SceneShader::RT_FLAG_SER_ENABLED) == 0);
	CHECK(((sanitized >> SceneShader::RT_SAMPLE_COUNT_SHIFT) & SceneShader::RT_SAMPLE_COUNT_MASK) == 4);
	CHECK(((sanitized >> SceneShader::RT_MAX_BOUNCES_SHIFT) & SceneShader::RT_MAX_BOUNCES_MASK) == 2);
}

TEST_CASE("[MetalRT] PRESENTATION resets temporal presentation history on discontinuities") {
	using namespace RendererSceneRenderImplementation;
	PathtracingPresentationHistory history;
	const Transform3D camera;
	const Projection projection = Projection::create_perspective(70.0, 1.0, 0.05, 100.0);

	uint32_t reasons = history.begin_frame(10, 1.0 / 60.0, camera, camera, projection, projection);
	CHECK((reasons & PT_PRESENTATION_HISTORY_RESET_CONTEXT) != 0);
	CHECK((reasons & ~PT_PRESENTATION_HISTORY_RESET_CONTEXT) == 0);

	reasons = history.begin_frame(11, 1.0 / 60.0, camera, camera, projection, projection);
	CHECK(reasons == PT_PRESENTATION_HISTORY_RESET_NONE);

	reasons = history.begin_frame(14, 1.0 / 60.0, camera, camera, projection, projection);
	CHECK((reasons & PT_PRESENTATION_HISTORY_RESET_FRAME_GAP) != 0);

	Transform3D cut_camera;
	cut_camera.origin = Vector3(10.0, 0.0, 0.0);
	reasons = history.begin_frame(15, 1.0 / 60.0, cut_camera, camera, projection, projection);
	CHECK((reasons & PT_PRESENTATION_HISTORY_RESET_CAMERA_CUT) != 0);

	const Projection cut_projection = Projection::create_perspective(50.0, 1.0, 0.05, 100.0);
	reasons = history.begin_frame(16, 1.0 / 60.0, cut_camera, cut_camera, cut_projection, projection);
	CHECK((reasons & PT_PRESENTATION_HISTORY_RESET_PROJECTION_CUT) != 0);

	reasons = history.begin_frame(17, 0.5, cut_camera, cut_camera, cut_projection, cut_projection);
	CHECK((reasons & PT_PRESENTATION_HISTORY_RESET_LONG_FRAME) != 0);
}

TEST_CASE("[MetalRT] PRESENTATION keeps NVIDIA SER disabled on the Metal compute lane") {
	const uint32_t requested = SceneShader::rt_flags_pack(SceneShader::RT_FLAG_SER_ENABLED, 1, 1);
	const uint32_t sanitized = SceneShader::sanitize_compute_rt_flags(requested);
	CHECK((sanitized & SceneShader::RT_FLAG_SER_ENABLED) == 0);
}

TEST_CASE("[MetalRT] MetalFX denoising enables path-tracing guide output") {
	RendererEnvironmentStorage *environment_storage = RendererEnvironmentStorage::get_singleton();
	REQUIRE(environment_storage != nullptr);
	RID environment = environment_storage->environment_allocate();
	environment_storage->environment_initialize(environment);
	environment_storage->environment_set_pathtracing(environment, true, 0, 1, 1, RSE::PT_DENOISER_METALFX);

	uint32_t flags = SceneShader::compute_rt_flags(environment, false);
	CHECK((flags & SceneShader::RT_FLAG_DENOISER_GUIDES_ENABLED) != 0);
	CHECK((SceneShader::sanitize_compute_rt_flags(flags) & SceneShader::RT_FLAG_DENOISER_GUIDES_ENABLED) != 0);

	environment_storage->environment_set_pathtracing(environment, true, 0, 1, 1, RSE::PT_DENOISER_NONE);
	flags = SceneShader::compute_rt_flags(environment, false);
	CHECK((flags & SceneShader::RT_FLAG_DENOISER_GUIDES_ENABLED) == 0);
	environment_storage->environment_free(environment);
}

TEST_CASE("[MetalRT] SCENE_GEOMETRY preserves front-face winding across mirrored transforms") {
	using namespace RendererSceneRenderImplementation;
	const uint32_t flip = RD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FLIP_FACING_BIT;
	const uint32_t opaque = RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;

	Transform3D regular;
	CHECK(rt_instance_flags_apply_transform_winding(flip | opaque, regular) == (flip | opaque));

	Transform3D mirrored;
	mirrored.basis.scale(Vector3(-1.0, 1.0, 1.0));
	CHECK(rt_instance_flags_apply_transform_winding(flip | opaque, mirrored) == opaque);
	CHECK(rt_instance_flags_apply_transform_winding(opaque, mirrored) == (flip | opaque));
}

TEST_CASE("[MetalRT] SCENE_GEOMETRY partitions native opaque and query traversal") {
	using namespace RendererSceneRenderImplementation;
	const uint32_t opaque = RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;
	CHECK(rt_instance_traversal_mask(opaque, 0) == RT_INSTANCE_MASK_OPAQUE_TRIANGLE);
	CHECK(rt_instance_traversal_mask(0, 0) == RT_INSTANCE_MASK_QUERY);
	CHECK(rt_instance_traversal_mask(opaque, RT_GEOM_FLAG_PROCEDURAL) == RT_INSTANCE_MASK_QUERY);
	CHECK((RT_INSTANCE_MASK_OPAQUE_TRIANGLE | RT_INSTANCE_MASK_QUERY) == RT_INSTANCE_MASK_ALL);
}

TEST_CASE("[MetalRT] A query TLAS retains the original scene indices and masks") {
	using namespace RendererSceneRenderImplementation;
	LocalVector<RD::AccelerationStructureInstance> instances;
	CHECK(rt_query_instances(instances).is_empty());
	instances.resize(4);
	instances[0].mask = RT_INSTANCE_MASK_OPAQUE_TRIANGLE;
	instances[1].mask = RT_INSTANCE_MASK_QUERY;
	instances[1].id = 27;
	instances[1].transform.origin = Vector3(1, 2, 3);
	instances[2].mask = 0;
	instances[3].mask = RT_INSTANCE_MASK_ALL;
	instances[3].id = 82;
	const auto query = rt_query_instances(instances);
	REQUIRE(query.size() == 2);
	CHECK(query[0].id == 27);
	CHECK(query[0].transform.origin == Vector3(1, 2, 3));
	CHECK(query[0].mask == RT_INSTANCE_MASK_QUERY);
	CHECK(query[1].id == 82);
	CHECK(query[1].mask == RT_INSTANCE_MASK_ALL);
	CHECK(instances.size() == 4);
}

TEST_CASE("[MetalRT] Wavefront scratch covers a partial strip within the viewport budget") {
	using State = RendererSceneRenderImplementation::RTViewportState;
	CHECK(State::wavefront_rows(Size2i(0, 720)) == 0);
	CHECK(State::wavefront_rows(Size2i(100, -1)) == 0);
	CHECK(State::wavefront_rows(Size2i(1280, 720)) == 720);
	CHECK(State::wavefront_rows(Size2i(1920, 1080)) == 544);
	CHECK(State::wavefront_rows(Size2i(1920, 543)) == 543);
	for (int width : { 1441, 1920, 3840, 7680 }) {
		const int rows = State::wavefront_rows(Size2i(width, 2161));
		REQUIRE(rows > 0);
		CHECK(rows % 8 == 0);
		CHECK(rows * width * State::WAVEFRONT_STRIDE <= State::WAVEFRONT_BUDGET);
	}
}

TEST_CASE("[MetalRT] Wavefront queries keep guides, procedural hits and multisampling separate") {
	const uint32_t one = 1u << SceneShader::RT_SAMPLE_COUNT_SHIFT;
	const uint32_t split = SceneShader::RT_FLAG_WAVEFRONT;
	const uint32_t shade = SceneShader::RT_FLAG_SHADE_PASS;
	CHECK(SceneShader::can_split_queries(one | SceneShader::RT_FLAG_MIXED_ALPHA, false));
	CHECK_FALSE(SceneShader::can_split_queries(one, true));
	CHECK_FALSE(SceneShader::can_split_queries(one * 2, false));
	CHECK_FALSE(SceneShader::can_split_queries(0, false));
	CHECK(SceneShader::compute_mode(one) == 0);
	CHECK(SceneShader::compute_mode(one | split) == 2);
	CHECK(SceneShader::compute_mode(one | split | shade) == 2);
	CHECK(SceneShader::compute_mode(one | split | SceneShader::RT_FLAG_GUIDE_PASS) == 3);
	CHECK(SceneShader::needs_shade_pipeline(one | split));
	CHECK_FALSE(SceneShader::needs_shade_pipeline(one | split | SceneShader::RT_FLAG_GUIDE_PASS));
	CHECK_FALSE(SceneShader::needs_shade_pipeline(one));
	CHECK(SceneShader::make_compute_material_variant_key(one | split, 1) == SceneShader::make_compute_material_variant_key(one | split | shade, 1));
}

TEST_CASE("[MetalRT] MATERIAL material ABI carries dispatch, alpha, identity, and custom uniforms") {
	using namespace RendererSceneRenderImplementation;
	CHECK(sizeof(RT_MaterialData) == 112);
	CHECK(offsetof(RT_MaterialData, uniform_address) == 88);
	CHECK(offsetof(RT_MaterialData, alpha_scissor_threshold) == 96);
	CHECK(offsetof(RT_MaterialData, dispatch_index) == 100);
	CHECK(offsetof(RT_MaterialData, material_id) == 104);
	CHECK((RT_MAT_FLAG_ALPHA_SCISSOR & RT_MAT_FLAG_CUSTOM_SHADER) == 0);
	CHECK((RT_MAT_FLAG_HAS_ALBEDO_TEX & RT_MAT_FLAG_HAS_ORM_TEX) == 0);
	CHECK((RT_MAT_FLAG_HAS_ALBEDO_TEX | RT_MAT_FLAG_HAS_ORM_TEX) == (32u | 64u));

	RT_MaterialData material = {};
	material.uniform_address = 0x1020304050607080ULL;
	material.alpha_scissor_threshold = 0.47f;
	material.dispatch_index = 19;
	material.material_id = 73;
	material.flags = RT_MAT_FLAG_ALPHA_SCISSOR | RT_MAT_FLAG_CUSTOM_SHADER | RT_MAT_FLAG_HAS_ALBEDO_TEX;
	CHECK(material.uniform_address == 0x1020304050607080ULL);
	CHECK(material.alpha_scissor_threshold == doctest::Approx(0.47f));
	CHECK(material.dispatch_index == 19);
	CHECK(material.material_id == 73);
}

TEST_CASE("[MetalRT] MATERIAL material cache key invalidates on RID, parameters, and shader generation") {
	using namespace RendererSceneRenderImplementation;
	CHECK(rt_material_cache_needs_refresh(false, 7, 11, 7, 11));
	CHECK_FALSE(rt_material_cache_needs_refresh(true, 7, 11, 7, 11));
	CHECK(rt_material_cache_needs_refresh(true, 7, 11, 8, 11));
	CHECK(rt_material_cache_needs_refresh(true, 7, 11, 7, 12));

	uint32_t requested_flags = SceneShader::rt_flags_pack(
			SceneShader::RT_FLAG_DEBUG_VIS_ENABLED | SceneShader::RT_FLAG_FOG_ENABLED, 4, 2);
	SceneShader::ComputeMaterialVariantKey first = SceneShader::make_compute_material_variant_key(requested_flags, 3);
	SceneShader::ComputeMaterialVariantKey cached = SceneShader::make_compute_material_variant_key(
			SceneShader::rt_flags_pack(SceneShader::RT_FLAG_NONE, 4, 2), 3);
	SceneShader::ComputeMaterialVariantKey reloaded = SceneShader::make_compute_material_variant_key(requested_flags, 4);
	CHECK(first == cached);
	CHECK_FALSE(first == reloaded);
}

TEST_CASE("[MetalRT] AGGREGATE_COMPILATION compute aggregate debounce waits for a quiet finalize pass") {
	SceneShader::ComputeCompileDebounce debounce;
	CHECK(debounce.is_ready(0));
	CHECK_FALSE(debounce.is_ready(1));
	// A sequential arrival restarts the quiet-pass window.
	CHECK_FALSE(debounce.is_ready(2));
	CHECK(debounce.is_ready(2));
	CHECK(debounce.is_ready(2));
	CHECK_FALSE(debounce.is_ready(3));
	CHECK(debounce.is_ready(3));
}

TEST_CASE("[MetalRT] AGGREGATE_COMPILATION active views get their material variants first") {
	HashMap<uint32_t, SceneShader::PipelineBundle> bundles;
	CHECK_FALSE(bool(SceneShader::next_compute_rebuild(bundles)));
	for (uint32_t i = 0; i < 6; i++) {
		SceneShader::PipelineBundle &bundle = bundles[i];
		bundle.initial_pipeline_built = i != 4;
		bundle.dirty = i != 5;
		bundle.last_requested_frame = i == 3 ? 2 : i;
	}
	// Two variants of the current view retain their original order.
	// Older variants still run once the active ones have been serviced.
	for (uint32_t expected : { 2u, 3u, 1u, 0u }) {
		auto next = SceneShader::next_compute_rebuild(bundles);
		REQUIRE(bool(next));
		CHECK(next->key == expected);
		next->value.dirty = false;
	}
	CHECK_FALSE(bool(SceneShader::next_compute_rebuild(bundles)));
	bundles[4].initial_pipeline_built = true;
	auto next = SceneShader::next_compute_rebuild(bundles);
	REQUIRE(bool(next));
	CHECK(next->key == 4);
}

TEST_CASE("[MetalRT] AGGREGATE_COMPILATION aggregate cache insertion never overwrites an owner") {
	HashMap<uint64_t, RID> cache;
	const RID first = RID::from_uint64(11);
	const RID duplicate = RID::from_uint64(22);
	REQUIRE(SceneShader::compute_cache_insert_if_absent(cache, 7, first));
	CHECK_FALSE(SceneShader::compute_cache_insert_if_absent(cache, 7, duplicate));
	REQUIRE(cache.getptr(7) != nullptr);
	CHECK(*cache.getptr(7) == first);
}

TEST_CASE("[MetalRT] ACCELERATION_LIMITS TLAS growth stays standard at the limit boundary") {
	using namespace RendererSceneRenderImplementation;
	constexpr uint64_t standard_limit = 1ull << 24;
	CHECK(rt_tlas_growth_capacity((1u << 23) + 1, standard_limit) == standard_limit);
	CHECK(rt_tlas_growth_capacity((uint32_t)standard_limit, standard_limit) == standard_limit);
	CHECK(rt_tlas_growth_capacity((uint32_t)standard_limit + 1, standard_limit) == standard_limit + 1);
}

TEST_CASE("[MetalRT] MATERIAL custom uniform and bindless texture writes stay within their BDA record") {
	using namespace RendererSceneRenderImplementation;
	CHECK(rt_material_buffer_write_fits(0, 16, 32));
	CHECK(rt_material_buffer_write_fits(28, 4, 32));
	CHECK_FALSE(rt_material_buffer_write_fits(29, 4, 32));
	CHECK_FALSE(rt_material_buffer_write_fits(UINT32_MAX, 4, 32));
}

TEST_CASE("[MetalRT] PROCEDURAL validates explicit and fallback procedural bounds") {
	using namespace RendererSceneRenderImplementation;
	const float valid_bounds[] = {
		-1.0f,
		-0.5f,
		-2.0f,
		1.0f,
		0.5f,
		2.0f,
		2.0f,
		1.0f,
		-1.0f,
		3.0f,
		4.0f,
		1.0f,
	};
	RTProceduralBoundsValidation validation;
	String error;
	REQUIRE(rt_procedural_bounds_validate(Span<const float>(valid_bounds), AABB(), validation, error));
	CHECK(error.is_empty());
	CHECK(validation.source == RTProceduralBoundsSource::EXPLICIT);
	CHECK(validation.count == 2);

	const AABB fallback(Vector3(-0.5, -1.0, -1.5), Vector3(1.0, 2.0, 3.0));
	REQUIRE(rt_procedural_bounds_validate(Span<const float>(), fallback, validation, error));
	CHECK(validation.source == RTProceduralBoundsSource::FALLBACK);
	CHECK(validation.count == 1);

	const float incomplete[] = { -1.0f, -1.0f, -1.0f, 1.0f, 1.0f };
	CHECK_FALSE(rt_procedural_bounds_validate(Span<const float>(incomplete), fallback, validation, error));
	CHECK(error.contains("complete"));

	const float flat[] = { -1.0f, -1.0f, 0.0f, 1.0f, 1.0f, 0.0f };
	CHECK_FALSE(rt_procedural_bounds_validate(Span<const float>(flat), fallback, validation, error));
	CHECK(error.contains("strictly greater"));

	const float inverted[] = { 1.0f, -1.0f, -1.0f, -1.0f, 1.0f, 1.0f };
	CHECK_FALSE(rt_procedural_bounds_validate(Span<const float>(inverted), fallback, validation, error));
	CHECK(error.contains("AABB 0"));

	float non_finite[] = { -1.0f, -1.0f, -1.0f, Math::NaN, 1.0f, 1.0f };
	CHECK_FALSE(rt_procedural_bounds_validate(Span<const float>(non_finite), fallback, validation, error));
	CHECK(error.contains("non-finite"));

	CHECK_FALSE(rt_procedural_bounds_validate(Span<const float>(), AABB(Vector3(), Vector3(1.0, 0.0, 1.0)), validation, error));
	CHECK(error.contains("positive volume"));
}

TEST_CASE("[MetalRT] PROCEDURAL procedural geometry ABI preserves IDs and hit attributes") {
	using namespace RendererSceneRenderImplementation;
	CHECK(sizeof(RT_GeometryData) == 128);
	CHECK(offsetof(RT_GeometryData, flags) == 68);
	CHECK(offsetof(RT_GeometryData, aabb_size_x) == 72);

	RT_GeometryData geometry = {};
	geometry.vertex_buffer_address = 0x0102030405060708ULL;
	geometry.primitive_count = 3;
	geometry.flags = RT_GEOM_FLAG_PROCEDURAL;
	CHECK(geometry.vertex_buffer_address == 0x0102030405060708ULL);
	CHECK(geometry.primitive_count == 3);
	CHECK((geometry.flags & RT_GEOM_FLAG_PROCEDURAL) != 0);
}

} // namespace TestSceneShaderRaytracing
