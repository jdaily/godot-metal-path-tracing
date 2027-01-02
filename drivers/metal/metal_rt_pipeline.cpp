/**************************************************************************/
/*  metal_rt_pipeline.cpp                                                 */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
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

#include "metal_objects_shared.h"
#include "metal_rt_shader_lowering.h"

#include "core/os/os.h"

bool MDRaytracingPipeline::configure_shader_groups(VectorView<RDD::PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<RDD::HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, String *r_error) {
	shader_groups.clear();
	intersection_functions.clear();
	raygen_group_count = 0;
	miss_group_count = 0;
	hit_group_count = 0;
	max_trace_recursion_depth = 0;
	uses_compute_lane = false;
	if (r_error != nullptr) {
		r_error->clear();
	}

	auto fail = [r_error](const String &p_message) {
		if (r_error != nullptr) {
			*r_error = p_message;
		}
		return false;
	};
	auto valid_stage = [&](uint32_t p_shader_index, RDD::ShaderStage p_stage) {
		return p_shader_index < p_shaders.size() && p_shaders[p_shader_index].shader && p_shaders[p_shader_index].shader_stage == p_stage;
	};

	if (p_raygen_shader_indices.size() == 0) {
		return fail("A Metal raytracing pipeline requires at least one ray-generation group.");
	}
	if (p_max_trace_recursion_depth == 0) {
		return fail("The Metal raytracing software recursion budget must be greater than zero.");
	}

	// PATH_TRACER compute lane: the ray-generation group may be a re-expressed
	// ray-query compute kernel instead of an RT-pipeline stage. That kernel is
	// monolithic — raygen, miss, and hit logic are inlined — so it must be the
	// only shader in the pipeline; miss and hit groups are retained purely as
	// stable SBT records.
	const bool compute_lane = p_raygen_shader_indices[0] < p_shaders.size() && p_shaders[p_raygen_shader_indices[0]].shader_stage == RDD::SHADER_STAGE_COMPUTE;
	if (compute_lane) {
		if (p_raygen_shader_indices.size() != 1) {
			return fail("A Metal compute-lane raytracing pipeline requires exactly one ray-generation group (the re-expressed kernel is monolithic).");
		}
		if (p_miss_shader_indices.size() != 0) {
			return fail("A Metal compute-lane raytracing pipeline cannot reference miss shaders; miss logic is inlined in the re-expressed kernel.");
		}
		for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
			const RDD::HitGroup &input = p_hit_groups[i];
			if (input.closest_hit_shader_index != UINT32_MAX || input.any_hit_shader_index != UINT32_MAX || input.intersection_shader_index != UINT32_MAX) {
				return fail(vformat("Hit group %d references shader stages, but the Metal compute lane inlines hit logic; only empty (sentinel) hit groups are accepted.", i));
			}
		}
	}

	// Slot zero is Metal's system opaque-triangle intersection function. Every
	// triangle hit group can share it because hit/any-hit logic is inlined by the
	// compute lowering rather than represented by independent visible functions.
	IntersectionFunction opaque_triangle;
	opaque_triangle.type = IntersectionFunctionType::OPAQUE_TRIANGLE;
	intersection_functions.push_back(opaque_triangle);

	for (uint32_t i = 0; i < p_raygen_shader_indices.size(); i++) {
		const uint32_t shader_index = p_raygen_shader_indices[i];
		if (!valid_stage(shader_index, compute_lane ? RDD::SHADER_STAGE_COMPUTE : RDD::SHADER_STAGE_RAYGEN)) {
			return fail(vformat("Ray-generation group %d references an invalid shader stage index (%d).", i, shader_index));
		}
		ShaderGroup group;
		group.type = ShaderGroupType::RAYGEN;
		group.general_shader_index = shader_index;
		shader_groups.push_back(group);
	}
	raygen_group_count = p_raygen_shader_indices.size();

	for (uint32_t i = 0; i < p_miss_shader_indices.size(); i++) {
		const uint32_t shader_index = p_miss_shader_indices[i];
		if (!valid_stage(shader_index, RDD::SHADER_STAGE_MISS)) {
			return fail(vformat("Miss group %d references an invalid shader stage index (%d).", i, shader_index));
		}
		ShaderGroup group;
		group.type = ShaderGroupType::MISS;
		group.general_shader_index = shader_index;
		shader_groups.push_back(group);
	}
	miss_group_count = p_miss_shader_indices.size();
	uses_compute_lane = compute_lane;

	for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
		const RDD::HitGroup &input = p_hit_groups[i];
		ShaderGroup group;
		group.closest_hit_shader_index = input.closest_hit_shader_index;
		group.any_hit_shader_index = input.any_hit_shader_index;
		group.intersection_shader_index = input.intersection_shader_index;

		if (input.closest_hit_shader_index != UINT32_MAX && !valid_stage(input.closest_hit_shader_index, RDD::SHADER_STAGE_CLOSEST_HIT)) {
			return fail(vformat("Hit group %d references an invalid closest-hit shader stage index (%d).", i, input.closest_hit_shader_index));
		}
		if (input.any_hit_shader_index != UINT32_MAX && !valid_stage(input.any_hit_shader_index, RDD::SHADER_STAGE_ANY_HIT)) {
			return fail(vformat("Hit group %d references an invalid any-hit shader stage index (%d).", i, input.any_hit_shader_index));
		}
		if (input.intersection_shader_index != UINT32_MAX && !valid_stage(input.intersection_shader_index, RDD::SHADER_STAGE_INTERSECTION)) {
			return fail(vformat("Hit group %d references an invalid intersection shader stage index (%d).", i, input.intersection_shader_index));
		}

		const bool empty = input.closest_hit_shader_index == UINT32_MAX && input.any_hit_shader_index == UINT32_MAX && input.intersection_shader_index == UINT32_MAX;
		if (empty) {
			group.type = ShaderGroupType::EMPTY_HIT;
		} else if (input.intersection_shader_index == UINT32_MAX) {
			group.type = ShaderGroupType::TRIANGLE_HIT;
			group.intersection_function_table_index = 0;
		} else {
			group.type = ShaderGroupType::PROCEDURAL_HIT;
			group.intersection_function_table_index = intersection_functions.size();
			IntersectionFunction procedural;
			procedural.type = IntersectionFunctionType::PROCEDURAL;
			procedural.shader_index = input.intersection_shader_index;
			intersection_functions.push_back(procedural);
		}
		shader_groups.push_back(group);
	}
	hit_group_count = p_hit_groups.size();
	max_trace_recursion_depth = p_max_trace_recursion_depth;
	return true;
}

// The compute tracer uses grid coordinates and checks image bounds. A
// profiling override can change its 2D packing within the compiled limits.
MTL::Size MDRaytracingPipeline::resolve_trace_threads(const String &p_override, MTL::Size p_reflected, MTL::Size p_max_dimensions, NS::UInteger p_max_threads) {
	if (p_override.is_empty() || p_reflected.depth != 1) {
		return p_reflected;
	}
	const Vector<String> parts = p_override.split("x");
	if (parts.size() != 2) {
		return p_reflected;
	}

	// Reject malformed and oversized input before conversion or multiplication.
	for (const String &part : parts) {
		if (part.length() > 10 || !part.is_valid_int()) {
			return p_reflected;
		}
	}
	const int64_t width = parts[0].to_int();
	const int64_t height = parts[1].to_int();
	if (width <= 0 || height <= 0 || uint64_t(width) > p_max_dimensions.width || uint64_t(height) > p_max_dimensions.height || uint64_t(width) > p_max_threads / uint64_t(height)) {
		return p_reflected;
	}
	return MTL::Size(width, height, 1);
}

// The compiler can trade register usage against the maximum permitted group
// size. This optional ceiling is independent of the actual dispatch geometry.
// A profiling override of that geometry takes precedence over this experiment.
NS::UInteger MDRaytracingPipeline::trace_thread_limit(const String &p_limit, MTL::Size p_local, NS::UInteger p_max_threads) {
	if (p_limit.is_empty() || p_limit.length() > 10 || !p_limit.is_valid_int() || p_local.depth != 1 || !p_local.width || !p_local.height) {
		return 0;
	}
	const int64_t limit = p_limit.to_int();
	if (limit <= 0 || uint64_t(limit) > p_max_threads || p_local.width > uint64_t(limit) / p_local.height) {
		return 0;
	}
	return NS::UInteger(limit);
}

bool MDRaytracingPipeline::supports_native_secondary(uint32_t p_flags) {
	// SceneShaderRaytracing emits MIXED_ALPHA only for nonprocedural scenes.
	constexpr uint32_t opaque = 1u << 4;
	constexpr uint32_t mixed = 1u << 5;
	constexpr uint32_t guides = 1u << 6;
	constexpr uint32_t wavefront = 1u << 9;
	constexpr uint32_t shade = 1u << 10;
	return (p_flags & (opaque | mixed | guides | wavefront | shade)) == (mixed | wavefront);
}

// A function handle belongs to exactly one linked pipeline. Each table
// covers the full shader binding table, including the default material.
static NS::SharedPtr<MTL::IntersectionFunctionTable> _make_cutout_table(MTL::ComputePipelineState *p_state, MTL::Function *p_callback, uint32_t p_count) {
	auto desc = NS::TransferPtr(MTL::IntersectionFunctionTableDescriptor::alloc()->init());
	desc->setFunctionCount(p_count);
	auto result = NS::TransferPtr(p_state->newIntersectionFunctionTable(desc.get()));
	auto handle = p_state->functionHandle(p_callback);
	if (!result || !handle) {
		return {};
	}
	for (uint32_t slot = 0; slot < p_count; ++slot) {
		result->setFunction(handle, slot);
	}
	return result;
}

bool MDRaytracingPipeline::try_native_secondary(MTL::Device *p_device, const MDLibrary &p_library, uint32_t p_flags, MTL::Size p_local) {
	if (!p_library.secondary_source || !supports_native_secondary(p_flags) || !uses_compute_lane || !hit_group_count ||
			intersection_functions.size() != 1 || !p_local.width || !p_local.height || p_local.depth != 1) {
		return false;
	}

	// Compile a separate entry point so a failure cannot invalidate main0,
	// its shader cache entry, or another specialization of the same shader.
	NS::Error *error = nullptr;
	auto fallback = [&error](const char *p_stage) {
		print_verbose(vformat("Metal RT: secondary query fallback (%s) %s", p_stage, error ? String::utf8(error->localizedDescription()->utf8String()) : String()));
		return false;
	};
	auto options = NS::TransferPtr(MTL::CompileOptions::alloc()->init());
	options->setLanguageVersion(p_library.secondary_version);
	auto lib = NS::TransferPtr(p_device->newLibrary(p_library.secondary_source.get(), options.get(), &error));
	if (!lib) {
		return fallback("compile");
	}
	auto constants = NS::TransferPtr(MTL::FunctionConstantValues::alloc()->init());
	constants->setConstantValue(&p_flags, MTL::DataTypeUInt, NS::UInteger(0));
	auto kernel = NS::TransferPtr(lib->newFunction(MTLSTR("main0"), constants.get(), &error));
	auto callback = NS::TransferPtr(lib->newFunction(MTLSTR("godot_accept_cutout"), constants.get(), &error));
	if (!kernel || !callback) {
		return fallback("specialization");
	}
	auto descriptor = NS::TransferPtr(MTL::ComputePipelineDescriptor::alloc()->init());
	descriptor->setComputeFunction(kernel.get());
	auto linked = NS::TransferPtr(MTL::LinkedFunctions::alloc()->init());
	linked->setFunctions(NS::Array::array(callback.get()));
	descriptor->setLinkedFunctions(linked.get());
	auto pipeline = NS::TransferPtr(p_device->newComputePipelineState(descriptor.get(), MTL::PipelineOptionNone, nullptr, &error));
	if (!pipeline || pipeline->maxTotalThreadsPerThreadgroup() < p_local.width * p_local.height) {
		return fallback("link or workgroup size");
	}

	auto table = _make_cutout_table(pipeline.get(), callback.get(), hit_group_count);
	if (!table) {
		return fallback("intersection table");
	}

#ifdef DEBUG_ENABLED
	secondary_reference = state;
#endif
	const String override_size = OS::get_singleton()->get_environment("GODOT_MTL_RT_TG");
	threads_per_threadgroup = resolve_trace_threads(override_size, p_local, p_device->maxThreadsPerThreadgroup(), pipeline->maxTotalThreadsPerThreadgroup());

	// Each linked kernel needs its own handles. If the dedicated kernel
	// cannot run the same threadgroup, keep the combined native path.
	if (p_library.has_dedicated_secondary) {
		auto fn = NS::TransferPtr(lib->newFunction(MTLSTR("godot_secondary"), constants.get(), &error));
		auto split_callback = p_library.short_secondary_payload ? NS::TransferPtr(lib->newFunction(MTLSTR("godot_accept_short"), constants.get(), &error)) : callback;
		if (fn && split_callback) {
			linked->setFunctions(NS::Array::array(split_callback.get()));
			descriptor->setLinkedFunctions(linked.get());
			descriptor->setComputeFunction(fn.get());
			auto split = NS::TransferPtr(p_device->newComputePipelineState(descriptor.get(), MTL::PipelineOptionNone, nullptr, &error));
			if (split && split->maxTotalThreadsPerThreadgroup() >= threads_per_threadgroup.width * threads_per_threadgroup.height) {
				dedicated_table = _make_cutout_table(split.get(), split_callback.get(), hit_group_count);
				if (dedicated_table) {
					dedicated_secondary = split;
					if (p_library.short_secondary_payload) {
						print_verbose("Metal RT: short secondary payload linked");
					}
					if (OS::get_singleton()->get_environment("GODOT_MTL_RT_COMPACT_SECONDARY") == "1") {
						print_verbose(vformat("Metal RT: compact secondary linked (threads=%dx%d, simd=%d)", threads_per_threadgroup.width, threads_per_threadgroup.height, split->threadExecutionWidth()));
					}
					print_verbose(vformat("Metal RT: dedicated secondary linked (flags=0x%x, slots=%d)", p_flags, hit_group_count));
				}
			}
		}
		if (!dedicated_secondary) {
			print_verbose("Metal RT: dedicated secondary unavailable, using combined native kernel");
		}
	}
	intersection_function_table = table;
	intersection_function_count = hit_group_count;
	state = pipeline;
	print_verbose(vformat("Metal RT: native secondary cutouts active (flags=0x%x, slots=%d)", p_flags, hit_group_count));
	return true;
}

void MDRaytracingPipeline::try_grouped_shade(MTL::Device *p_device, const MDLibrary &p_library, uint32_t p_flags) {
	constexpr uint32_t shade = 1u << 10;
	if (!(p_flags & shade) || !supports_native_secondary(p_flags & ~shade) || !p_library.secondary_source ||
			threads_per_threadgroup.width != 8 || threads_per_threadgroup.height != 8 || threads_per_threadgroup.depth != 1) {
		return;
	}
	NS::Error *error = nullptr;
	auto fallback = [&error](const char *p_stage) {
		print_verbose(vformat("Metal RT: grouped shading unavailable (%s) %s", p_stage, error ? String::utf8(error->localizedDescription()->utf8String()) : String()));
	};
	auto options = NS::TransferPtr(MTL::CompileOptions::alloc()->init());
	options->setLanguageVersion(p_library.secondary_version);
	auto lib = NS::TransferPtr(p_device->newLibrary(p_library.grouped_shade_source.get(), options.get(), &error));
	if (!lib) {
		return fallback("compile");
	}
	auto constants = NS::TransferPtr(MTL::FunctionConstantValues::alloc()->init());
	constants->setConstantValue(&p_flags, MTL::DataTypeUInt, NS::UInteger(0));
	auto kernel = NS::TransferPtr(lib->newFunction(MTLSTR("main0"), constants.get(), &error));
	if (!kernel) {
		return fallback("specialization");
	}
	auto descriptor = NS::TransferPtr(MTL::ComputePipelineDescriptor::alloc()->init());
	descriptor->setComputeFunction(kernel.get());
	NS::SharedPtr<MTL::Function> callback;
	if (p_library.has_native_shadows) {
		callback = NS::TransferPtr(lib->newFunction(MTLSTR("godot_accept_cutout"), constants.get(), &error));
		if (!callback || !hit_group_count || intersection_functions.size() != 1) {
			return fallback("shadow callback");
		}
		auto linked = NS::TransferPtr(MTL::LinkedFunctions::alloc()->init());
		linked->setFunctions(NS::Array::array(callback.get()));
		descriptor->setLinkedFunctions(linked.get());
	}
	auto compiled = NS::TransferPtr(p_device->newComputePipelineState(descriptor.get(), MTL::PipelineOptionNone, nullptr, &error));
	constexpr uint32_t side = MetalRTShaderLowering::GROUPED_SHADE_SIDE;
	if (!compiled || compiled->maxTotalThreadsPerThreadgroup() < side * side) {
		return fallback("link or workgroup size");
	}
	if (callback) {
		grouped_table = _make_cutout_table(compiled.get(), callback.get(), hit_group_count);
		if (!grouped_table) {
			return fallback("shadow table");
		}
		print_verbose("Metal RT: native shadow cutouts linked");
	}
	grouped_shade = compiled;
	print_verbose("Metal RT: grouped secondary shading linked");
}

bool MDRaytracingPipeline::create_compute_lane(MTL::Device *p_device, MTL::Function *p_function, MTL::Size p_local, String *r_error) {
	state.reset();
	intersection_function_table.reset();
	intersection_function_count = 0;
	if (r_error != nullptr) {
		r_error->clear();
	}

	auto fail = [r_error](const String &p_message) {
		if (r_error != nullptr) {
			*r_error = p_message;
		}
		return false;
	};

	if (!uses_compute_lane) {
		return fail("The Metal raytracing pipeline groups were not configured for the compute lane.");
	}
	if (p_device == nullptr || !p_device->supportsRaytracing()) {
		return fail("Metal ray tracing is not supported by this device.");
	}
	if (p_function == nullptr) {
		return fail("The Metal compute-lane kernel function is not valid.");
	}
	if (p_local.width == 0 || p_local.height == 0 || p_local.depth == 0) {
		return fail("The Metal compute-lane workgroup size must be non-zero in every dimension.");
	}

	const String override_size = OS::get_singleton()->get_environment("GODOT_MTL_RT_TG");
	String thread_limit = OS::get_singleton()->get_environment("GODOT_MTL_RT_MAX_THREADS");
#ifdef MACOS_ENABLED
	// Software traversal on Apple GPUs benefits from the larger compiler
	// ceiling. Keep the driver default on hardware RT and non-Apple GPUs.
	if (thread_limit.is_empty() && p_device->supportsFamily(MTL::GPUFamilyApple7) && !p_device->supportsFamily(MTL::GPUFamilyApple9)) {
		thread_limit = "1024";
	}
#endif
	const NS::UInteger limit = override_size.is_empty() ? trace_thread_limit(thread_limit, p_local, p_device->maxThreadsPerThreadgroup().width) : 0;
	NS::Error *error = nullptr;
	if (limit) {
		NS::SharedPtr<MTL::ComputePipelineDescriptor> desc = NS::TransferPtr(MTL::ComputePipelineDescriptor::alloc()->init());
		desc->setComputeFunction(p_function);
		desc->setMaxTotalThreadsPerThreadgroup(limit);
		// trace_rays dispatches whole groups, including at strip boundaries.
		// Verify the SIMD promise against the compiled state before using it.
		desc->setThreadGroupSizeIsMultipleOfThreadExecutionWidth(true);
		state = NS::TransferPtr(p_device->newComputePipelineState(desc.get(), MTL::PipelineOptionNone, nullptr, &error));
		const NS::UInteger threads = p_local.width * p_local.height;
		if (state && (!state->threadExecutionWidth() || threads % state->threadExecutionWidth() != 0 || threads > state->maxTotalThreadsPerThreadgroup())) {
			state.reset();
		}
		if (state) {
			print_verbose(vformat("Metal RT: compiled thread limit %d, dispatch %d x %d", state->maxTotalThreadsPerThreadgroup(), p_local.width, p_local.height));
		} else {
			print_verbose("Metal RT: falling back to the default compute pipeline.");
		}
	}
	if (!state) {
		error = nullptr;
		state = NS::TransferPtr(p_device->newComputePipelineState(p_function, &error));
	}
	if (!state) {
		return fail(error != nullptr ? String::utf8(error->localizedDescription()->utf8String()) : String("Unknown Metal compute-pipeline creation error."));
	}
	threads_per_threadgroup = resolve_trace_threads(override_size, p_local, p_device->maxThreadsPerThreadgroup(), state->maxTotalThreadsPerThreadgroup());

	// Ray-query kernels step candidates through metal::raytracing::
	// intersection_query; no intersection-function table is bound. Procedural
	// hit groups therefore remain rejected on this lane until visible-function
	// lowering exists (docs/rt_metal_port/pathtracer_launch.md).
	return true;
}

bool MDRaytracingPipeline::get_shader_group_handles(uint32_t p_group_index_offset, VectorView<uint32_t> p_group_indices, uint8_t *r_data, uint32_t p_data_stride_bytes, String *r_error) const {
	if (r_error != nullptr) {
		r_error->clear();
	}
	auto fail = [r_error](const String &p_message) {
		if (r_error != nullptr) {
			*r_error = p_message;
		}
		return false;
	};

	if (p_data_stride_bytes < SHADER_GROUP_HANDLE_SIZE || (p_data_stride_bytes % SHADER_GROUP_HANDLE_ALIGNMENT) != 0) {
		return fail(vformat("Metal shader-group data stride (%d) must be at least %d bytes and aligned to %d bytes.", p_data_stride_bytes, SHADER_GROUP_HANDLE_SIZE, SHADER_GROUP_HANDLE_ALIGNMENT));
	}
	if (p_group_indices.size() > 0 && r_data == nullptr) {
		return fail("Metal shader-group handle output is null.");
	}

	for (uint32_t i = 0; i < p_group_indices.size(); i++) {
		const uint64_t group_index_64 = uint64_t(p_group_index_offset) + p_group_indices[i];
		if (group_index_64 >= uint64_t(shader_groups.size())) {
			return fail(vformat("Metal shader-group index (%d + %d) is out of range.", p_group_index_offset, p_group_indices[i]));
		}
		const uint32_t group_index = uint32_t(group_index_64);
		const ShaderGroup &group = shader_groups[group_index];
		ShaderGroupHandle handle;
		handle.group_index = group_index;
		handle.intersection_function_table_index = group.intersection_function_table_index;
		handle.type = group.type;

		memset(r_data, 0, p_data_stride_bytes);
		memcpy(r_data, &handle, sizeof(handle));
		r_data += p_data_stride_bytes;
	}
	return true;
}
