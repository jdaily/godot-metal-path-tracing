/**************************************************************************/
/*  metal3_objects.cpp                                                    */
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
/* "Software"), to deal in the Software without restriction, including    */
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

/**************************************************************************/
/*                                                                        */
/* Portions of this code were derived from MoltenVK.                      */
/*                                                                        */
/* Copyright (c) 2015-2023 The Brenwill Workshop Ltd.                     */
/* (http://www.brenwill.com)                                              */
/*                                                                        */
/* Licensed under the Apache License, Version 2.0 (the "License");        */
/* you may not use this file except in compliance with the License.       */
/* You may obtain a copy of the License at                                */
/*                                                                        */
/*     http://www.apache.org/licenses/LICENSE-2.0                         */
/*                                                                        */
/* Unless required by applicable law or agreed to in writing, software    */
/* distributed under the License is distributed on an "AS IS" BASIS,      */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or        */
/* implied. See the License for the specific language governing           */
/* permissions and limitations under the License.                         */
/**************************************************************************/

#include "metal3_objects.h"

#include "core/os/os.h"
#include "drivers/metal/metal_rt_shader_lowering.h"
#include "drivers/metal/metal_utils.h"
#include "drivers/metal/pixel_formats.h"
#include "drivers/metal/rendering_device_driver_metal3.h"
#include "drivers/metal/rendering_shader_container_metal.h"

#include <algorithm>
#include <dispatch/dispatch.h>

using namespace MTL3;

MDCommandBuffer::MDCommandBuffer(MTL::CommandQueue *p_queue, ::RenderingDeviceDriverMetal *p_device_driver, MDLevelFences *p_level_fences) :
		_scratch(p_device_driver->get_allocator()), queue(p_queue) {
	device_driver = p_device_driver;
	type = MDCommandBufferStateType::None;
	sync_mode = device_driver->sync_mode;
	_level_fences = p_level_fences;
}

void MDCommandBuffer::_encode_residency(MTL::RenderCommandEncoder *p_enc) {
	if (sync_mode == RDM::SyncMode::HazardTracking) {
		return; // ResourceTracker handles residency + hazards.
	}
	MetalAllocator *alloc = device_driver->get_allocator();
	if (alloc->get_heap_generation() != _resident_heaps_generation) {
		_resident_heaps.clear();
		_resident_heaps_generation = alloc->get_heaps(_resident_heaps);
	}
	p_enc->useHeaps(_resident_heaps.ptr(), _resident_heaps.size(), MTL::RenderStageVertex | MTL::RenderStageFragment);
	device_driver->encode_imported_resources(p_enc);
}

void MDCommandBuffer::_encode_residency(MTL::ComputeCommandEncoder *p_enc) {
	if (sync_mode == RDM::SyncMode::HazardTracking) {
		return;
	}
	MetalAllocator *alloc = device_driver->get_allocator();
	if (alloc->get_heap_generation() != _resident_heaps_generation) {
		_resident_heaps.clear();
		_resident_heaps_generation = alloc->get_heaps(_resident_heaps);
	}
	p_enc->useHeaps(_resident_heaps.ptr(), _resident_heaps.size());
	device_driver->encode_imported_resources(p_enc);
}

// Both render stages on both sides. Narrower masks (update after fragment, wait
// before vertex) would allow more overlap, but the graph does not tell us which
// stage of a pass reads or writes, so use the conservative mask.
static constexpr MTL::RenderStages RENDER_FENCE_STAGES = MTL::RenderStageVertex | MTL::RenderStageFragment;

void MDCommandBuffer::_fence_wait(MTL::RenderCommandEncoder *p_enc) {
	MTL::Fence *fence = _fence_to_wait();
	if (p_enc && fence) {
		p_enc->waitForFence(fence, RENDER_FENCE_STAGES);
	}
}

void MDCommandBuffer::_fence_wait(MTL::ComputeCommandEncoder *p_enc) {
	MTL::Fence *fence = _fence_to_wait();
	if (p_enc && fence) {
		p_enc->waitForFence(fence);
	}
}

void MDCommandBuffer::_fence_wait(MTL::BlitCommandEncoder *p_enc) {
	MTL::Fence *fence = _fence_to_wait();
	if (p_enc && fence) {
		p_enc->waitForFence(fence);
	}
}

void MDCommandBuffer::_fence_update(MTL::RenderCommandEncoder *p_enc) {
	if (!p_enc) {
		return;
	}
	if (MTL::Fence *fence = _fence_to_update()) {
		p_enc->updateFence(fence, RENDER_FENCE_STAGES);
	}
}

void MDCommandBuffer::_fence_update(MTL::ComputeCommandEncoder *p_enc) {
	if (!p_enc) {
		return;
	}
	if (MTL::Fence *fence = _fence_to_update()) {
		p_enc->updateFence(fence);
	}
}

void MDCommandBuffer::_fence_update(MTL::BlitCommandEncoder *p_enc) {
	if (!p_enc) {
		return;
	}
	if (MTL::Fence *fence = _fence_to_update()) {
		p_enc->updateFence(fence);
	}
}

#ifdef DEBUG_ENABLED
static bool profile_trace_enabled() {
	static const bool enabled = OS::get_singleton()->get_environment("GODOT_MTL_RT_COUNTERS") == "1";
	return enabled;
}

static uint32_t profile_capacity(bool p_initial) {
	// Extra slots are only useful during scene loading. Keep the normal
	// profiler footprint for later strips and uninstrumented runs.
	static const bool extended = OS::get_singleton()->get_environment("GODOT_MTL_RT_BUILD_COUNTERS") == "1";
	return p_initial && extended && profile_trace_enabled() ? 4096 : 512;
}

static bool profile_passes_enabled() {
	static const bool enabled = OS::get_singleton()->get_environment("GODOT_MTL_PASS_COUNTERS") == "1";
	return enabled;
}
#endif

void MDCommandBuffer::begin_label(const char *p_label_name, const Color &p_color) {
	NS::SharedPtr<NS::String> s = NS::TransferPtr(NS::String::alloc()->init(p_label_name, NS::UTF8StringEncoding));
	switch (type) {
		case MDCommandBufferStateType::None:
			command_labels.push_back(s);
			command_buffer()->pushDebugGroup(s.get());
			break;
		case MDCommandBufferStateType::Render:
			render.encoder->pushDebugGroup(s.get());
			break;
		case MDCommandBufferStateType::InlineRender:
			inline_render.encoder->pushDebugGroup(s.get());
			break;
		case MDCommandBufferStateType::Compute:
			compute.encoder->pushDebugGroup(s.get());
			break;
		case MDCommandBufferStateType::Blit:
			blit.encoder->pushDebugGroup(s.get());
			break;
		case MDCommandBufferStateType::AccelerationStructure:
			refit.encoder->pushDebugGroup(s.get());
			break;
	}
	label_stack.push_back({ type, false });
#ifdef DEBUG_ENABLED
	if (profile_active) {
		profile_labels.push_back(String::utf8(p_label_name));
	}
#endif
}

void MDCommandBuffer::end_label() {
	if (label_stack.is_empty()) {
		return;
	}
#ifdef DEBUG_ENABLED
	if (!profile_labels.is_empty()) {
		profile_labels.remove_at(profile_labels.size() - 1);
	}
#endif
	LabelStackEntry entry = label_stack[label_stack.size() - 1];
	label_stack.remove_at(label_stack.size() - 1);
	if (entry.stale) {
		return;
	}
	switch (entry.type) {
		case MDCommandBufferStateType::None:
			command_labels.remove_at(command_labels.size() - 1);
			command_buffer()->popDebugGroup();
			break;
		case MDCommandBufferStateType::Render:
			render.encoder->popDebugGroup();
			break;
		case MDCommandBufferStateType::InlineRender:
			inline_render.encoder->popDebugGroup();
			break;
		case MDCommandBufferStateType::Compute:
			compute.encoder->popDebugGroup();
			break;
		case MDCommandBufferStateType::Blit:
			blit.encoder->popDebugGroup();
			break;
		case MDCommandBufferStateType::AccelerationStructure:
			refit.encoder->popDebugGroup();
			break;
	}
}

void MDCommandBuffer::_pop_active_encoder_labels() {
	if (type == MDCommandBufferStateType::None) {
		return;
	}
	for (int64_t i = (int64_t)label_stack.size() - 1; i >= 0; i--) {
		LabelStackEntry &entry = label_stack[i];
		if (entry.stale || entry.type != type) {
			continue;
		}
		switch (type) {
			case MDCommandBufferStateType::Render:
				render.encoder->popDebugGroup();
				break;
			case MDCommandBufferStateType::InlineRender:
				inline_render.encoder->popDebugGroup();
				break;
			case MDCommandBufferStateType::Compute:
				compute.encoder->popDebugGroup();
				break;
			case MDCommandBufferStateType::Blit:
				blit.encoder->popDebugGroup();
				break;
			case MDCommandBufferStateType::AccelerationStructure:
				refit.encoder->popDebugGroup();
				break;
			case MDCommandBufferStateType::None:
				break;
		}
		entry.stale = true;
	}
}

void MDCommandBuffer::_begin() {
	DEV_ASSERT(!commandBuffer && !state_begin);
	state_begin = true;
#ifdef DEBUG_ENABLED
	// Arm at startup, sample only the requested command buffers. Long scene
	// loads can exhaust the device counter pool before the first camera.
	profile_active = profile_passes_enabled() && OS::get_singleton()->get_environment("GODOT_MTL_PASS_ACTIVE") == "1";
#endif
	binding_cache.clear();
	_scratch.reset();
	inline_render.reset();
	release_resources();
}

MDCommandBuffer::Alloc MDCommandBuffer::allocate_arg_buffer(uint32_t p_size) {
	return _scratch.allocate(p_size);
}

void MDCommandBuffer::_end() {
	switch (type) {
		case MDCommandBufferStateType::None:
			return;
		case MDCommandBufferStateType::Render:
			return render_end_pass();
		case MDCommandBufferStateType::InlineRender:
			return _end_inline_render();
		case MDCommandBufferStateType::Compute:
			return _end_compute_dispatch();
		case MDCommandBufferStateType::Blit:
			return _end_blit();
		case MDCommandBufferStateType::AccelerationStructure:
			return _end_refit();
	}
}

void MDCommandBuffer::_commit() {
	end();
#ifdef DEBUG_ENABLED
	if (!profile_passes.is_empty()) {
		_finish_pass_profile();
	}
#endif
	commandBuffer->commit();
#ifdef DEBUG_ENABLED
	profile_samples.reset();
	profile_next = 0;
#endif
	commandBuffer.reset();
	trace_invocations = 0;
	trace_segments.clear();
	blas_builds = 0;
	build_segment = false;
	state_begin = false;
}

MTL::CommandBuffer *MDCommandBuffer::command_buffer() {
	DEV_ASSERT(state_begin);
	if (!commandBuffer) {
		commandBuffer = NS::RetainPtr(queue->commandBuffer());
	}
	return commandBuffer.get();
}

void MDCommandBuffer::pipeline_barrier(BitField<RDD::PipelineStageBits> p_src_stages,
		BitField<RDD::PipelineStageBits> p_dst_stages,
		VectorView<RDD::MemoryAccessBarrier> p_memory_barriers,
		VectorView<RDD::BufferBarrier> p_buffer_barriers,
		VectorView<RDD::TextureBarrier> p_texture_barriers,
		VectorView<RDD::AccelerationStructureBarrier> p_acceleration_structure_barriers) {
	// Nothing to do. Ordering between levels is carried by the level fences,
	// which are driven by command_group_begin/command_group_end. The only live
	// caller for Metal is the render graph's _group_barriers_for_render_commands;
	// the transfer-worker calls in rendering_device.cpp are gated on
	// API_TRAIT_TEXTURES_REQUIRE_LAYOUT_TRANSITIONS, which Metal returns false
	// for, and RenderingDevice exposes no public barrier API.
	DEV_ASSERT(!(render.encoder || compute.encoder || blit.encoder || inline_render.encoder || refit.encoder));
}

#pragma mark - Timestamp

// metal-cpp does not expose MTLCounterDontSample or MTLCounterErrorValue.
static constexpr NS::UInteger COUNTER_DONT_SAMPLE = NS::UIntegerMax;
static constexpr uint64_t COUNTER_ERROR_VALUE = UINT64_MAX;

QueryPool *QueryPool::create(MTL::Device *p_device, uint32_t p_count) {
	MTL::CounterSet *counter_set = nullptr;
	NS::Array *counter_sets = p_device->counterSets();
	for (NS::UInteger i = 0; i < counter_sets->count(); i++) {
		MTL::CounterSet *cs = counter_sets->object<MTL::CounterSet>(i);
		if (cs->name()->isEqualToString(MTL::CommonCounterSetTimestamp)) {
			counter_set = cs;
			break;
		}
	}
	if (counter_set == nullptr) {
		return nullptr;
	}

	NS::SharedPtr<MTL::CounterSampleBufferDescriptor> desc = NS::TransferPtr(MTL::CounterSampleBufferDescriptor::alloc()->init());
	desc->setCounterSet(counter_set);
	// Shared storage makes the samples resolvable on the CPU, so no blit pass is
	// needed to convert them.
	desc->setStorageMode(MTL::StorageModeShared);
	desc->setSampleCount(p_count);

	NS::Error *error = nullptr;
	NS::SharedPtr<MTL::CounterSampleBuffer> sample_buffer = NS::TransferPtr(p_device->newCounterSampleBuffer(desc.get(), &error));
	ERR_FAIL_COND_V_MSG(error != nullptr, nullptr, vformat("Failed to create counter sample buffer: %s", String(error->localizedDescription()->utf8String())));

	QueryPool *pool = memnew(QueryPool);
	pool->sample_buffer = sample_buffer;
	pool->dummy_buffer = NS::TransferPtr(p_device->newBuffer(1, MTL::ResourceStorageModePrivate | MTL::ResourceHazardTrackingModeUntracked));
	pool->count = p_count;
	return pool;
}

void QueryPool::get_results(uint32_t p_count, uint64_t *r_results) {
	NS::Data *data = sample_buffer->resolveCounterRange(NS::Range::Make(0, p_count));
	ERR_FAIL_NULL(data);
	const MTL::CounterResultTimestamp *src = (const MTL::CounterResultTimestamp *)data->bytes();
	uint64_t last = 0;
	for (uint32_t i = 0; i < p_count; i++) {
		// A slot the GPU never wrote resolves to the error value; hold the previous
		// reading so the profiler reports a zero length span rather than garbage.
		last = src[i].timestamp == COUNTER_ERROR_VALUE ? last : src[i].timestamp;
		r_results[i] = last;
	}
}

void MDCommandBuffer::timestamp_write(QueryPool *p_pool, uint32_t p_index, MTL::Fence *p_fence) {
	end();

	NS::SharedPtr<MTL::BlitPassDescriptor> desc = NS::TransferPtr(MTL::BlitPassDescriptor::alloc()->init());
	MTL::BlitPassSampleBufferAttachmentDescriptor *sba = desc->sampleBufferAttachments()->object(0);
	sba->setSampleBuffer(p_pool->get_sample_buffer());
	sba->setStartOfEncoderSampleIndex(p_index);
	sba->setEndOfEncoderSampleIndex(COUNTER_DONT_SAMPLE);

	// A self contained encoder: the state machine stays in the None state, so this
	// must not go through _ensure_blit_encoder(), which cannot take a descriptor.
	MTL::BlitCommandEncoder *enc = command_buffer()->blitCommandEncoder(desc.get());
#ifdef DEV_ENABLED
	enc->setLabel(NS::String::string(vformat("Timestamp %03d", p_index).utf8().get_data(), NS::UTF8StringEncoding));
#endif
	_fence_wait(enc);
	enc->waitForFence(p_fence);
	// An encoder with no commands may be elided, which would drop the sample.
	enc->fillBuffer(p_pool->get_dummy_buffer(), NS::Range::Make(0, 1), 0);
	_fence_update(enc);
	enc->updateFence(p_fence);
	enc->endEncoding();
}

void MDCommandBuffer::bind_pipeline(RDD::PipelineID p_pipeline) {
	MDPipeline *p = (MDPipeline *)(p_pipeline.id);

	// End the current encoder if the new pipeline requires a new encoder type.
	if (type == MDCommandBufferStateType::InlineRender) {
		_end_inline_render();
	} else if (type == MDCommandBufferStateType::Blit) {
		_end_blit();
	} else if (type == MDCommandBufferStateType::AccelerationStructure) {
		_end_refit();
	}

	if (p->type == MDPipelineType::Render) {
		DEV_ASSERT(type == MDCommandBufferStateType::Render);
		MDRenderPipeline *rp = (MDRenderPipeline *)p;

		if (!render.encoder) {
			// This error would happen if the render pass failed.
			ERR_FAIL_NULL_MSG(render.desc.get(), "Render pass descriptor is null.");

			// This condition occurs when there are no attachments when calling render_next_subpass()
			// and is due to the SUPPORTS_FRAGMENT_SHADER_WITH_ONLY_SIDE_EFFECTS flag.
			render.desc->setDefaultRasterSampleCount(static_cast<NS::UInteger>(rp->sample_count));

			render.encoder = NS::RetainPtr(command_buffer()->renderCommandEncoder(render.desc.get()));
			render.clear_arg_buffer_cache();
			render.encoder_raster = MDRenderPipeline::RasterState();
			_encode_residency(render.encoder.get());
			_fence_wait(render.encoder.get());
		}

		if (render.pipeline != rp) {
			if (render.pipeline && render.pipeline->shader != rp->shader) {
				// Push constants belong to the previous shader; RD requires them to be supplied again.
				render.dirty.clear_flag(RenderState::DIRTY_PUSH);
				push_constant_binding = MetalPushConstantBinding();
				if (render.pipeline->shader->uses_argument_buffers != rp->shader->uses_argument_buffers) {
					// Baked and runtime-compiled shaders can differ in binding model (direct slot vs argument buffers).
					// Both write the same encoder buffer slots, but each tracks them in its own cache.
					binding_cache.buffers.clear();
					render.clear_arg_buffer_cache();
				}
			}
			render.dirty.set_flag((RenderState::DirtyFlag)(RenderState::DIRTY_PIPELINE | RenderState::DIRTY_RASTER));
			// Mark all uniforms as dirty, as variants of a shader pipeline may have a different entry point ABI,
			// due to setting force_active_argument_buffer_resources = true for spirv_cross::CompilerMSL::Options.
			//
			// binding_cache is kept, so unchanged bindings are not reissued. Slots written outside the
			// cache (push constants, view mask) are invalidated at the write site in _render_set_dirty_state.
			render.mark_uniforms_dirty();
			render.pipeline = rp;
			render.raster_state = rp->raster_state;
		}
	} else if (p->type == MDPipelineType::Compute || p->type == MDPipelineType::Raytracing) {
		DEV_ASSERT(type == MDCommandBufferStateType::Compute);

		MDPipeline *cp = p;
		if (compute.pipeline != cp) {
			if (compute.pipeline && compute.pipeline->get_compute_shader() != cp->get_compute_shader()) {
				// Push constants belong to the previous shader; RD requires them to be supplied again.
				compute.dirty.clear_flag(ComputeState::DIRTY_PUSH);
				push_constant_binding = MetalPushConstantBinding();
			}
			compute.dirty.set_flag(ComputeState::DIRTY_PIPELINE);
			binding_cache.clear();
			compute.mark_uniforms_dirty();
			compute.pipeline = p;
		}
	}
}

void MDCommandBuffer::mark_push_constants_dirty() {
	switch (type) {
		case MDCommandBufferStateType::Render:
			render.dirty.set_flag(RenderState::DirtyFlag::DIRTY_PUSH);
			break;
		case MDCommandBufferStateType::Compute:
			compute.dirty.set_flag(ComputeState::DirtyFlag::DIRTY_PUSH);
			break;
		default:
			break;
	}
}

#ifdef DEBUG_ENABLED
template <typename Descriptor, typename Factory>
auto MDCommandBuffer::_profile_aux_encoder(const char *p_stage, Factory p_factory) {
	// Loading a large scene can record thousands of geometry builds.
	// Bound their samples so the first trace and later passes still fit.
	if (profile_active && profile_trace_enabled() && profile_next + 2 <= profile_capacity(trace_segments.is_empty()) - 192 && _reserve_samples(2)) {
		auto desc = NS::TransferPtr(Descriptor::alloc()->init());
		auto *attachment = desc->sampleBufferAttachments()->object(0);
		attachment->setSampleBuffer(profile_samples.get());
		attachment->setStartOfEncoderSampleIndex(profile_next);
		attachment->setEndOfEncoderSampleIndex(profile_next + 1);
		if (auto *encoder = p_factory(desc.get())) {
			profile_passes.push_back({ profile_next, false, profile_labels.is_empty() ? String() : profile_labels[profile_labels.size() - 1], p_stage });
			profile_next += 2;
			return encoder;
		}
	}
	return p_factory(nullptr);
}
#endif

MTL::BlitCommandEncoder *MDCommandBuffer::_ensure_blit_encoder() {
	switch (type) {
		case MDCommandBufferStateType::None:
			break;
		case MDCommandBufferStateType::Render:
			render_end_pass();
			break;
		case MDCommandBufferStateType::InlineRender:
			_end_inline_render();
			break;
		case MDCommandBufferStateType::Compute:
			_end_compute_dispatch();
			break;
		case MDCommandBufferStateType::Blit:
			return blit.encoder.get();
		case MDCommandBufferStateType::AccelerationStructure:
			_end_refit();
			break;
	}

	type = MDCommandBufferStateType::Blit;
#ifdef DEBUG_ENABLED
	blit.encoder = NS::RetainPtr(_profile_aux_encoder<MTL::BlitPassDescriptor>("blit", [this](MTL::BlitPassDescriptor *p_desc) {
		return p_desc ? command_buffer()->blitCommandEncoder(p_desc) : command_buffer()->blitCommandEncoder();
	}));
#else
	blit.encoder = NS::RetainPtr(command_buffer()->blitCommandEncoder());
#endif
	_fence_wait(blit.encoder.get());

	return blit.encoder.get();
}

void MDCommandBuffer::resolve_texture(RDD::TextureID p_src_texture, RDD::TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, RDD::TextureID p_dst_texture, RDD::TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	MTL::Texture *src_tex = rid::get<RDM::TextureInfo>(p_src_texture)->texture.get();
	MTL::Texture *dst_tex = rid::get<RDM::TextureInfo>(p_dst_texture)->texture.get();

	NS::SharedPtr<MTL::RenderPassDescriptor> mtlRPD = NS::TransferPtr(MTL::RenderPassDescriptor::alloc()->init());
	MTL::RenderPassColorAttachmentDescriptor *mtlColorAttDesc = mtlRPD->colorAttachments()->object(0);
	mtlColorAttDesc->setLoadAction(MTL::LoadActionLoad);
	mtlColorAttDesc->setStoreAction(MTL::StoreActionMultisampleResolve);

	mtlColorAttDesc->setTexture(src_tex);
	mtlColorAttDesc->setResolveTexture(dst_tex);
	mtlColorAttDesc->setLevel(p_src_mipmap);
	mtlColorAttDesc->setSlice(p_src_layer);
	mtlColorAttDesc->setResolveLevel(p_dst_mipmap);
	mtlColorAttDesc->setResolveSlice(p_dst_layer);
	MTL::RenderCommandEncoder *enc = get_new_render_encoder_with_descriptor(mtlRPD.get());
	enc->setLabel(MTLSTR("Resolve Image"));
	_set_inline_render_encoder(enc);
}

void MDCommandBuffer::clear_color_texture(RDD::TextureID p_texture, RDD::TextureLayout p_texture_layout, const Color &p_color, const RDD::TextureSubresourceRange &p_subresources) {
	MTL::Texture *src_tex = rid::get<RDM::TextureInfo>(p_texture)->texture.get();

	if (src_tex->parentTexture()) {
		// Clear via the parent texture rather than the view.
		src_tex = src_tex->parentTexture();
	}

	PixelFormats &pf = device_driver->get_pixel_formats();

	if (pf.isDepthFormat(src_tex->pixelFormat()) || pf.isStencilFormat(src_tex->pixelFormat())) {
		ERR_FAIL_MSG("invalid: depth or stencil texture format");
	}

	NS::SharedPtr<MTL::RenderPassDescriptor> desc = NS::TransferPtr(MTL::RenderPassDescriptor::alloc()->init());

	if (p_subresources.aspect.has_flag(RDD::TEXTURE_ASPECT_COLOR_BIT)) {
		MTL::RenderPassColorAttachmentDescriptor *caDesc = desc->colorAttachments()->object(0);
		caDesc->setTexture(src_tex);
		caDesc->setLoadAction(MTL::LoadActionClear);
		caDesc->setStoreAction(MTL::StoreActionStore);
		caDesc->setClearColor(MTL::ClearColor(p_color.r, p_color.g, p_color.b, p_color.a));

		// Extract the mipmap levels that are to be updated.
		uint32_t mipLvlStart = p_subresources.base_mipmap;
		uint32_t mipLvlCnt = p_subresources.mipmap_count;
		uint32_t mipLvlEnd = mipLvlStart + mipLvlCnt;

		NS::UInteger levelCount = src_tex->mipmapLevelCount();

		// Extract the cube or array layers (slices) that are to be updated.
		bool is3D = src_tex->textureType() == MTL::TextureType3D;
		uint32_t layerStart = is3D ? 0 : p_subresources.base_layer;
		uint32_t layerCnt = p_subresources.layer_count;
		uint32_t layerEnd = layerStart + layerCnt;

		const MetalFeatures &features = device_driver->get_device_properties().features;

		// Iterate across mipmap levels and layers, and perform an empty render to clear each.
		for (uint32_t mipLvl = mipLvlStart; mipLvl < mipLvlEnd; mipLvl++) {
			ERR_FAIL_INDEX_MSG(mipLvl, levelCount, "mip level out of range");

			caDesc->setLevel(mipLvl);

			// If a 3D image, we need to get the depth for each level.
			if (is3D) {
				layerCnt = mipmapLevelSizeFromTexture(src_tex, mipLvl).depth;
				layerEnd = layerStart + layerCnt;
			}

			if ((features.layeredRendering && src_tex->sampleCount() == 1) || features.multisampleLayeredRendering) {
				// We can clear all layers at once.
				if (is3D) {
					caDesc->setDepthPlane(layerStart);
				} else {
					caDesc->setSlice(layerStart);
				}
				desc->setRenderTargetArrayLength(layerCnt);
				MTL::RenderCommandEncoder *enc = get_new_render_encoder_with_descriptor(desc.get());
				enc->setLabel(MTLSTR("Clear Image"));
				if (mipLvl + 1 == mipLvlEnd) {
					_set_inline_render_encoder(enc);
				} else {
					_fence_update(enc);
					enc->endEncoding();
				}
			} else {
				for (uint32_t layer = layerStart; layer < layerEnd; layer++) {
					if (is3D) {
						caDesc->setDepthPlane(layer);
					} else {
						caDesc->setSlice(layer);
					}
					MTL::RenderCommandEncoder *enc = get_new_render_encoder_with_descriptor(desc.get());
					enc->setLabel(MTLSTR("Clear Image"));
					if (mipLvl + 1 == mipLvlEnd && layer + 1 == layerEnd) {
						_set_inline_render_encoder(enc);
					} else {
						_fence_update(enc);
						enc->endEncoding();
					}
				}
			}
		}
	}
}

void MDCommandBuffer::clear_buffer(RDD::BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	MTL::BlitCommandEncoder *blit_enc = _ensure_blit_encoder();
	const RDM::BufferInfo *buffer = (const RDM::BufferInfo *)p_buffer.id;

	blit_enc->fillBuffer(buffer->buffer.get(), NS::Range(p_offset, p_size), 0);
}

void MDCommandBuffer::clear_depth_stencil_texture(RDD::TextureID p_texture, RDD::TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const RDD::TextureSubresourceRange &p_subresources) {
	MTL::Texture *src_tex = rid::get<RDM::TextureInfo>(p_texture)->texture.get();

	if (src_tex->parentTexture()) {
		// Clear via the parent texture rather than the view.
		src_tex = src_tex->parentTexture();
	}

	PixelFormats &pf = device_driver->get_pixel_formats();

	bool is_depth_format = pf.isDepthFormat(src_tex->pixelFormat());
	bool is_stencil_format = pf.isStencilFormat(src_tex->pixelFormat());

	if (!is_depth_format && !is_stencil_format) {
		ERR_FAIL_MSG("invalid: color texture format");
	}

	bool clear_depth = is_depth_format && p_subresources.aspect.has_flag(RDD::TEXTURE_ASPECT_DEPTH_BIT);
	bool clear_stencil = is_stencil_format && p_subresources.aspect.has_flag(RDD::TEXTURE_ASPECT_STENCIL_BIT);

	if (clear_depth || clear_stencil) {
		NS::SharedPtr<MTL::RenderPassDescriptor> desc = NS::TransferPtr(MTL::RenderPassDescriptor::alloc()->init());

		MTL::RenderPassDepthAttachmentDescriptor *daDesc = desc->depthAttachment();
		if (clear_depth) {
			daDesc->setTexture(src_tex);
			daDesc->setLoadAction(MTL::LoadActionClear);
			daDesc->setStoreAction(MTL::StoreActionStore);
			daDesc->setClearDepth(p_depth);
		}

		MTL::RenderPassStencilAttachmentDescriptor *saDesc = desc->stencilAttachment();
		if (clear_stencil) {
			saDesc->setTexture(src_tex);
			saDesc->setLoadAction(MTL::LoadActionClear);
			saDesc->setStoreAction(MTL::StoreActionStore);
			saDesc->setClearStencil(p_stencil);
		}

		// Extract the mipmap levels that are to be updated.
		uint32_t mipLvlStart = p_subresources.base_mipmap;
		uint32_t mipLvlCnt = p_subresources.mipmap_count;
		uint32_t mipLvlEnd = mipLvlStart + mipLvlCnt;

		uint32_t levelCount = src_tex->mipmapLevelCount();

		// Extract the cube or array layers (slices) that are to be updated.
		bool is3D = src_tex->textureType() == MTL::TextureType3D;
		uint32_t layerStart = is3D ? 0 : p_subresources.base_layer;
		uint32_t layerCnt = p_subresources.layer_count;
		uint32_t layerEnd = layerStart + layerCnt;

		const MetalFeatures &features = device_driver->get_device_properties().features;

		// Iterate across mipmap levels and layers, and perform and empty render to clear each.
		for (uint32_t mipLvl = mipLvlStart; mipLvl < mipLvlEnd; mipLvl++) {
			ERR_FAIL_INDEX_MSG(mipLvl, levelCount, "mip level out of range");

			if (clear_depth) {
				daDesc->setLevel(mipLvl);
			}
			if (clear_stencil) {
				saDesc->setLevel(mipLvl);
			}

			// If a 3D image, we need to get the depth for each level.
			if (is3D) {
				layerCnt = mipmapLevelSizeFromTexture(src_tex, mipLvl).depth;
				layerEnd = layerStart + layerCnt;
			}

			if ((features.layeredRendering && src_tex->sampleCount() == 1) || features.multisampleLayeredRendering) {
				// We can clear all layers at once.
				if (is3D) {
					if (clear_depth) {
						daDesc->setDepthPlane(layerStart);
					}
					if (clear_stencil) {
						saDesc->setDepthPlane(layerStart);
					}
				} else {
					if (clear_depth) {
						daDesc->setSlice(layerStart);
					}
					if (clear_stencil) {
						saDesc->setSlice(layerStart);
					}
				}
				desc->setRenderTargetArrayLength(layerCnt);
				MTL::RenderCommandEncoder *enc = get_new_render_encoder_with_descriptor(desc.get());
				enc->setLabel(MTLSTR("Clear Image"));
				if (mipLvl + 1 == mipLvlEnd) {
					_set_inline_render_encoder(enc);
				} else {
					_fence_update(enc);
					enc->endEncoding();
				}
			} else {
				for (uint32_t layer = layerStart; layer < layerEnd; layer++) {
					if (is3D) {
						if (clear_depth) {
							daDesc->setDepthPlane(layer);
						}
						if (clear_stencil) {
							saDesc->setDepthPlane(layer);
						}
					} else {
						if (clear_depth) {
							daDesc->setSlice(layer);
						}
						if (clear_stencil) {
							saDesc->setSlice(layer);
						}
					}
					MTL::RenderCommandEncoder *enc = get_new_render_encoder_with_descriptor(desc.get());
					enc->setLabel(MTLSTR("Clear Image"));
					if (mipLvl + 1 == mipLvlEnd && layer + 1 == layerEnd) {
						_set_inline_render_encoder(enc);
					} else {
						_fence_update(enc);
						enc->endEncoding();
					}
				}
			}
		}
	}
}

void MDCommandBuffer::copy_buffer(RDD::BufferID p_src_buffer, RDD::BufferID p_dst_buffer, VectorView<RDD::BufferCopyRegion> p_regions) {
	const RDM::BufferInfo *src = (const RDM::BufferInfo *)p_src_buffer.id;
	const RDM::BufferInfo *dst = (const RDM::BufferInfo *)p_dst_buffer.id;

	MTL::BlitCommandEncoder *enc = _ensure_blit_encoder();

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		RDD::BufferCopyRegion region = p_regions[i];
		enc->copyFromBuffer(src->buffer.get(), region.src_offset,
				dst->buffer.get(), region.dst_offset, region.size);
	}
}

void MDCommandBuffer::copy_texture(RDD::TextureID p_src_texture, RDD::TextureID p_dst_texture, VectorView<RDD::TextureCopyRegion> p_regions) {
	MTL::Texture *src = rid::get<RDM::TextureInfo>(p_src_texture)->texture.get();
	MTL::Texture *dst = rid::get<RDM::TextureInfo>(p_dst_texture)->texture.get();

	MTL::BlitCommandEncoder *enc = _ensure_blit_encoder();
	PixelFormats &pf = device_driver->get_pixel_formats();

	MTL::PixelFormat src_fmt = src->pixelFormat();
	bool src_is_compressed = pf.getFormatType(src_fmt) == MTLFormatType::Compressed;
	MTL::PixelFormat dst_fmt = dst->pixelFormat();
	bool dst_is_compressed = pf.getFormatType(dst_fmt) == MTLFormatType::Compressed;

	// Validate copy.
	if (src->sampleCount() != dst->sampleCount() || pf.getBytesPerBlock(src_fmt) != pf.getBytesPerBlock(dst_fmt)) {
		ERR_FAIL_MSG("Cannot copy between incompatible pixel formats, such as formats of different pixel sizes, or between images with different sample counts.");
	}

	// If source and destination have different formats and at least one is compressed, a temporary buffer is required.
	bool need_tmp_buffer = (src_fmt != dst_fmt) && (src_is_compressed || dst_is_compressed);
	if (need_tmp_buffer) {
		ERR_FAIL_MSG("not implemented: copy with intermediate buffer");
	}

	NS::SharedPtr<MTL::Texture> src_view;
	if (src_fmt != dst_fmt) {
		src_view = NS::TransferPtr(src->newTextureView(dst_fmt));
		src = src_view.get();
	}

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		RDD::TextureCopyRegion region = p_regions[i];

		MTL::Size extent = MTLSizeFromVector3i(region.size);

		// If copies can be performed using direct texture-texture copying, do so.
		uint32_t src_level = region.src_subresources.mipmap;
		uint32_t src_base_layer = region.src_subresources.base_layer;
		MTL::Size src_extent = mipmapLevelSizeFromTexture(src, src_level);
		uint32_t dst_level = region.dst_subresources.mipmap;
		uint32_t dst_base_layer = region.dst_subresources.base_layer;
		MTL::Size dst_extent = mipmapLevelSizeFromTexture(dst, dst_level);

		// All layers may be copied at once, if the extent completely covers both images.
		if (src_extent == extent && dst_extent == extent) {
			enc->copyFromTexture(src, src_base_layer, src_level,
					dst, dst_base_layer, dst_level,
					region.src_subresources.layer_count, 1);
		} else {
			MTL::Origin src_origin = MTLOriginFromVector3i(region.src_offset);
			MTL::Size src_size = clampMTLSize(extent, src_origin, src_extent);
			uint32_t layer_count = 0;
			if ((src->textureType() == MTL::TextureType3D) != (dst->textureType() == MTL::TextureType3D)) {
				// In the case, the number of layers to copy is in extent.depth. Use that value,
				// then clamp the depth, so we don't try to copy more than Metal will allow.
				layer_count = extent.depth;
				src_size.depth = 1;
			} else {
				layer_count = region.src_subresources.layer_count;
			}
			MTL::Origin dst_origin = MTLOriginFromVector3i(region.dst_offset);

			for (uint32_t layer = 0; layer < layer_count; layer++) {
				// We can copy between a 3D and a 2D image easily. Just copy between
				// one slice of the 2D image and one plane of the 3D image at a time.
				if ((src->textureType() == MTL::TextureType3D) == (dst->textureType() == MTL::TextureType3D)) {
					enc->copyFromTexture(src, src_base_layer + layer, src_level, src_origin, src_size,
							dst, dst_base_layer + layer, dst_level, dst_origin);
				} else if (src->textureType() == MTL::TextureType3D) {
					enc->copyFromTexture(src, src_base_layer, src_level,
							MTL::Origin(src_origin.x, src_origin.y, src_origin.z + layer), src_size,
							dst, dst_base_layer + layer, dst_level, dst_origin);
				} else {
					DEV_ASSERT(dst->textureType() == MTL::TextureType3D);
					enc->copyFromTexture(src, src_base_layer + layer, src_level, src_origin, src_size,
							dst, dst_base_layer, dst_level,
							MTL::Origin(dst_origin.x, dst_origin.y, dst_origin.z + layer));
				}
			}
		}
	}
}

void MDCommandBuffer::copy_buffer_to_texture(RDD::BufferID p_src_buffer, RDD::TextureID p_dst_texture, VectorView<RDD::BufferTextureCopyRegion> p_regions) {
	_copy_texture_buffer(CopySource::Buffer, p_dst_texture, p_src_buffer, p_regions);
}

void MDCommandBuffer::copy_texture_to_buffer(RDD::TextureID p_src_texture, RDD::BufferID p_dst_buffer, VectorView<RDD::BufferTextureCopyRegion> p_regions) {
	_copy_texture_buffer(CopySource::Texture, p_src_texture, p_dst_buffer, p_regions);
}

void MDCommandBuffer::_copy_texture_buffer(CopySource p_source,
		RDD::TextureID p_texture,
		RDD::BufferID p_buffer,
		VectorView<RDD::BufferTextureCopyRegion> p_regions) {
	const RDM::BufferInfo *buffer = (const RDM::BufferInfo *)p_buffer.id;
	MTL::Texture *texture = rid::get<RDM::TextureInfo>(p_texture)->texture.get();

	MTL::BlitCommandEncoder *enc = _ensure_blit_encoder();

	PixelFormats &pf = device_driver->get_pixel_formats();
	MTL::PixelFormat mtlPixFmt = texture->pixelFormat();

	MTL::BlitOption options = MTL::BlitOptionNone;
	if (pf.isPVRTCFormat(mtlPixFmt)) {
		options |= MTL::BlitOptionRowLinearPVRTC;
	}

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		RDD::BufferTextureCopyRegion region = p_regions[i];

		uint32_t mip_level = region.texture_subresource.mipmap;
		MTL::Origin txt_origin = MTL::Origin(region.texture_offset.x, region.texture_offset.y, region.texture_offset.z);
		MTL::Size src_extent = mipmapLevelSizeFromTexture(texture, mip_level);
		MTL::Size txt_size = clampMTLSize(MTL::Size(region.texture_region_size.x, region.texture_region_size.y, region.texture_region_size.z),
				txt_origin,
				src_extent);

		uint32_t buffImgWd = region.texture_region_size.x;
		uint32_t buffImgHt = region.texture_region_size.y;

		NS::UInteger bytesPerRow = pf.getBytesPerRow(mtlPixFmt, buffImgWd);
		NS::UInteger bytesPerImg = pf.getBytesPerLayer(mtlPixFmt, bytesPerRow, buffImgHt);

		MTL::BlitOption blit_options = options;

		if (pf.isDepthFormat(mtlPixFmt) && pf.isStencilFormat(mtlPixFmt)) {
			// Don't reduce depths of 32-bit depth/stencil formats.
			if (region.texture_subresource.aspect == RDD::TEXTURE_ASPECT_DEPTH) {
				if (pf.getBytesPerTexel(mtlPixFmt) != 4) {
					bytesPerRow -= buffImgWd;
					bytesPerImg -= buffImgWd * buffImgHt;
				}
				blit_options |= MTL::BlitOptionDepthFromDepthStencil;
			} else if (region.texture_subresource.aspect == RDD::TEXTURE_ASPECT_STENCIL) {
				// The stencil component is always 1 byte per pixel.
				bytesPerRow = buffImgWd;
				bytesPerImg = buffImgWd * buffImgHt;
				blit_options |= MTL::BlitOptionStencilFromDepthStencil;
			}
		}

		if (!isArrayTexture(texture->textureType())) {
			bytesPerImg = 0;
		}

		if (p_source == CopySource::Buffer) {
			enc->copyFromBuffer(buffer->buffer.get(), region.buffer_offset,
					bytesPerRow, bytesPerImg, txt_size,
					texture, region.texture_subresource.layer, mip_level, txt_origin, blit_options);
		} else {
			enc->copyFromTexture(texture, region.texture_subresource.layer, mip_level,
					txt_origin, txt_size,
					buffer->buffer.get(), region.buffer_offset,
					bytesPerRow, bytesPerImg, blit_options);
		}
	}
}

MTL::RenderCommandEncoder *MDCommandBuffer::get_new_render_encoder_with_descriptor(MTL::RenderPassDescriptor *p_desc) {
	switch (type) {
		case MDCommandBufferStateType::None:
			break;
		case MDCommandBufferStateType::Render:
			render_end_pass();
			break;
		case MDCommandBufferStateType::InlineRender:
			_end_inline_render();
			break;
		case MDCommandBufferStateType::Compute:
			_end_compute_dispatch();
			break;
		case MDCommandBufferStateType::Blit:
			_end_blit();
			break;
		case MDCommandBufferStateType::AccelerationStructure:
			_end_refit();
			break;
	}

	MTL::RenderCommandEncoder *enc = command_buffer()->renderCommandEncoder(p_desc);
	_encode_residency(enc);
	_fence_wait(enc);
	return enc;
}

#pragma mark - Render Commands

void MDCommandBuffer::render_bind_uniform_sets(VectorView<RDD::UniformSetID> p_uniform_sets, RDD::ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);

	if (uint32_t new_size = p_first_set_index + p_set_count; render.uniform_sets.size() < new_size) {
		uint32_t s = render.uniform_sets.size();
		render.uniform_sets.resize(new_size);
		// Set intermediate values to null.
		std::fill(&render.uniform_sets[s], render.uniform_sets.end().operator->(), nullptr);
	}

	const MDShader *shader = (const MDShader *)p_shader.id;
	DynamicOffsetLayout layout = shader->dynamic_offset_layout;

	// Clear bits for sets being bound, then OR new values.
	for (uint32_t i = 0; i < p_set_count && render.dynamic_offsets != 0; i++) {
		uint32_t set_index = p_first_set_index + i;
		uint32_t count = layout.get_count(set_index);
		if (count > 0) {
			uint32_t shift = layout.get_offset_index_shift(set_index);
			uint32_t mask = ((1u << (count * 4u)) - 1u) << shift;
			render.dynamic_offsets &= ~mask; // Clear this set's bits
		}
	}
	render.dynamic_offsets |= p_dynamic_offsets;

	for (size_t i = 0; i < p_set_count; ++i) {
		MDUniformSet *set = (MDUniformSet *)(p_uniform_sets[i].id);

		uint32_t index = p_first_set_index + i;
		if (render.uniform_sets[index] != set || layout.get_count(index) > 0) {
			render.dirty.set_flag(RenderState::DIRTY_UNIFORMS);
			render.uniform_set_mask |= 1ULL << index;
			render.uniform_sets[index] = set;
		}
	}
}

void MDCommandBuffer::render_clear_attachments(VectorView<RDD::AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);

	const MDSubpass &subpass = render.get_subpass();

	uint32_t vertex_count = p_rects.size() * 6 * subpass.view_count;
	simd::float4 *vertices = ALLOCA_ARRAY(simd::float4, vertex_count);
	simd::float4 clear_colors[ClearAttKey::ATTACHMENT_COUNT];

	Size2i size = render.frameBuffer->size;
	Rect2i render_area = render.clip_to_render_area({ { 0, 0 }, size });
	size = Size2i(render_area.position.x + render_area.size.width, render_area.position.y + render_area.size.height);
	_populate_vertices(vertices, size, p_rects);

	ClearAttKey key;
	key.sample_count = render.pass->get_sample_count();
	if (subpass.view_count > 1) {
		key.enable_layered_rendering();
	}

	float depth_value = 0;
	uint32_t stencil_value = 0;

	for (uint32_t i = 0; i < p_attachment_clears.size(); i++) {
		const RDD::AttachmentClear &attClear = p_attachment_clears[i];
		uint32_t attachment_index;
		if (attClear.aspect.has_flag(RDD::TEXTURE_ASPECT_COLOR_BIT)) {
			attachment_index = attClear.color_attachment;
		} else {
			attachment_index = subpass.depth_stencil_reference.attachment;
		}

		const MDAttachment &mda = render.pass->attachments[attachment_index];
		if (attClear.aspect.has_flag(RDD::TEXTURE_ASPECT_COLOR_BIT)) {
			key.set_color_format(attachment_index, mda.format);

			clear_colors[attachment_index] = simd_make_float4(
					attClear.value.color.r,
					attClear.value.color.g,
					attClear.value.color.b,
					attClear.value.color.a);
		}

		if (attClear.aspect.has_flag(RDD::TEXTURE_ASPECT_DEPTH_BIT)) {
			key.set_depth_format(mda.format);
			depth_value = attClear.value.depth;
		}

		if (attClear.aspect.has_flag(RDD::TEXTURE_ASPECT_STENCIL_BIT)) {
			key.set_stencil_format(mda.format);
			stencil_value = attClear.value.stencil;
		}
	}
	clear_colors[ClearAttKey::DEPTH_INDEX] = simd_make_float4(depth_value);

	MTL::RenderCommandEncoder *enc = render.encoder.get();

	MDResourceCache &cache = device_driver->get_resource_cache();

	enc->pushDebugGroup(MTLSTR("ClearAttachments"));
	enc->setRenderPipelineState(cache.get_clear_render_pipeline_state(key, nullptr));

	MDRenderPipeline::RasterState clear_state = render.encoder_raster;
	clear_state.depth_stencil = cache.get_depth_stencil_state(key.is_depth_enabled(), key.is_stencil_enabled());
	clear_state.cull_mode = MTL::CullModeNone;
	clear_state.fill_mode = MTL::TriangleFillModeFill;
	clear_state.depth_bias = MDRenderPipeline::RasterState::DepthBias();
	clear_state.stencil.enabled = true;
	clear_state.stencil.front_reference = stencil_value;
	clear_state.stencil.back_reference = stencil_value;
	clear_state.apply(enc, render.encoder_raster);

	enc->setViewport(MTL::Viewport{ 0, 0, (double)size.width, (double)size.height, 0.0, 1.0 });
	enc->setScissorRect(MTL::ScissorRect{ 0, 0, (NS::UInteger)size.width, (NS::UInteger)size.height });

	enc->setVertexBytes(clear_colors, sizeof(clear_colors), 0);
	if (key.has_color_attachment()) {
		enc->setFragmentBytes(clear_colors, sizeof(clear_colors), 0);
	}
	enc->setVertexBytes(vertices, vertex_count * sizeof(vertices[0]), device_driver->get_metal_buffer_index_for_vertex_attribute_binding(VERT_CONTENT_BUFFER_INDEX));

	enc->drawPrimitives(MTL::PrimitiveTypeTriangle, (NS::UInteger)0, vertex_count);
	enc->popDebugGroup();

	render.dirty.set_flag((RenderState::DirtyFlag)(RenderState::DIRTY_PIPELINE | RenderState::DIRTY_RASTER));
	binding_cache.clear();
	render.clear_arg_buffer_cache();
	render.mark_uniforms_dirty({ 0 }); // Mark index 0 dirty, if there is already a binding for index 0.
	render.mark_viewport_dirty();
	render.mark_scissors_dirty();
	render.mark_vertex_dirty();
}

void MDCommandBuffer::_render_set_dirty_state() {
	_render_bind_uniform_sets();

	if (render.dirty.has_flag(RenderState::DIRTY_PUSH)) {
		uint32_t slot = push_constant_binding.get_binding();
		if (push_constant_binding.has(RDD::SHADER_STAGE_VERTEX)) {
			render.encoder->setVertexBytes(push_constant_data, push_constant_data_len, slot);
			render.arg_buffer_cache[RenderState::ARG_BUFFER_STAGE_VERTEX].invalidate_buffer(slot);
		}
		if (push_constant_binding.has(RDD::SHADER_STAGE_FRAGMENT)) {
			render.encoder->setFragmentBytes(push_constant_data, push_constant_data_len, slot);
			render.arg_buffer_cache[RenderState::ARG_BUFFER_STAGE_FRAGMENT].invalidate_buffer(slot);
		}
		binding_cache.invalidate_buffer(slot);
	}

	const MDSubpass &subpass = render.get_subpass();
	if (subpass.view_count > 1) {
		uint32_t view_range[2] = { 0, subpass.view_count };
		render.encoder->setVertexBytes(view_range, sizeof(view_range), VIEW_MASK_BUFFER_INDEX);
		render.encoder->setFragmentBytes(view_range, sizeof(view_range), VIEW_MASK_BUFFER_INDEX);
		binding_cache.invalidate_buffer(VIEW_MASK_BUFFER_INDEX);
	}

	if (render.dirty.has_flag(RenderState::DIRTY_PIPELINE)) {
		render.encoder->setRenderPipelineState(render.pipeline->state.get());
	}

	if (render.dirty.has_flag(RenderState::DIRTY_VIEWPORT)) {
		render.encoder->setViewports(reinterpret_cast<const MTL::Viewport *>(render.viewports.ptr()), render.viewports.size());
	}

	if (render.dirty.has_flag(RenderState::DIRTY_RASTER)) {
		if (render.raster_state.blend.enabled && render.blend_constants.has_value()) {
			render.raster_state.blend.set_color(*render.blend_constants);
		}
		render.raster_state.apply(render.encoder.get(), render.encoder_raster);
	}

	if (render.dirty.has_flag(RenderState::DIRTY_SCISSOR) && !render.scissors.is_empty()) {
		size_t len = render.scissors.size();
		MTL::ScissorRect *rects = ALLOCA_ARRAY(MTL::ScissorRect, len);
		for (size_t i = 0; i < len; i++) {
			rects[i] = render.clip_to_render_area(render.scissors[i]);
		}
		render.encoder->setScissorRects(rects, len);
	}

	if (render.dirty.has_flag(RenderState::DIRTY_VERTEX)) {
		uint32_t p_binding_count = render.vertex_buffers.size();
		if (p_binding_count > 0) {
			uint32_t first = device_driver->get_metal_buffer_index_for_vertex_attribute_binding(p_binding_count - 1);
			render.encoder->setVertexBuffers(render.vertex_buffers.ptr(), render.vertex_offsets.ptr(), NS::Range(first, p_binding_count));
		}
	}

	render.resource_tracker.encode(render.encoder.get());

	render.dirty.clear();
}

void ResourceTracker::merge_from(const ::ResourceUsageMap &p_from) {
	for (const KeyValue<StageResourceUsage, ::ResourceVector> &keyval : p_from) {
		ResourceVector *resources = _current.getptr(keyval.key);
		if (resources == nullptr) {
			resources = &_current.insert(keyval.key, ResourceVector())->value;
		}
		resources->reserve(resources->size() + keyval.value.size());

		MTL::Resource *const *keyval_ptr = (MTL::Resource *const *)(void *)keyval.value.ptr();

		// Helper to check if a resource needs to be added based on previous usage.
		auto should_add_resource = [this, usage = keyval.key](MTL::Resource *res) -> bool {
			ResourceUsageEntry *existing = _previous.getptr(res);
			if (existing == nullptr) {
				_previous.insert(res, usage);
				return true;
			}
			if (existing->usage != usage) {
				existing->usage |= usage;
				return true;
			}
			return false;
		};

		// 2-way merge of sorted resource lists.
		uint32_t i = 0, j = 0;
		while (i < resources->size() && j < keyval.value.size()) {
			MTL::Resource *current_res = resources->ptr()[i];
			MTL::Resource *new_res = keyval_ptr[j];

			if (current_res < new_res) {
				i++;
			} else if (current_res > new_res) {
				if (should_add_resource(new_res)) {
					resources->insert(i, new_res);
					i++;
				}
				j++;
			} else {
				i++;
				j++;
			}
		}

		// Append any remaining resources from the input.
		for (; j < keyval.value.size(); j++) {
			if (should_add_resource(keyval_ptr[j])) {
				resources->push_back(keyval_ptr[j]);
			}
		}
	}
}

void ResourceTracker::encode(MTL::RenderCommandEncoder *p_enc) {
	for (const KeyValue<StageResourceUsage, ResourceVector> &keyval : _current) {
		if (keyval.value.is_empty()) {
			continue;
		}

		MTL::ResourceUsage vert_usage = (MTL::ResourceUsage)resource_usage_for_stage(keyval.key, RDD::ShaderStage::SHADER_STAGE_VERTEX);
		MTL::ResourceUsage frag_usage = (MTL::ResourceUsage)resource_usage_for_stage(keyval.key, RDD::ShaderStage::SHADER_STAGE_FRAGMENT);
		const MTL::Resource **resources = (const MTL::Resource **)(void *)keyval.value.ptr();
		NS::UInteger count = keyval.value.size();
		if (vert_usage == frag_usage) {
			p_enc->useResources(resources, count, vert_usage, MTL::RenderStageVertex | MTL::RenderStageFragment);
		} else {
			if (vert_usage != 0) {
				p_enc->useResources(resources, count, vert_usage, MTL::RenderStageVertex);
			}
			if (frag_usage != 0) {
				p_enc->useResources(resources, count, frag_usage, MTL::RenderStageFragment);
			}
		}
	}

	// Keep the keys for now and clear the vectors to reduce churn.
	for (KeyValue<StageResourceUsage, ResourceVector> &v : _current) {
		v.value.clear();
	}
}

void ResourceTracker::encode(MTL::ComputeCommandEncoder *p_enc) {
	for (const KeyValue<StageResourceUsage, ResourceVector> &keyval : _current) {
		if (keyval.value.is_empty()) {
			continue;
		}
		MTL::ResourceUsage usage = (MTL::ResourceUsage)resource_usage_for_stage(keyval.key, RDD::ShaderStage::SHADER_STAGE_COMPUTE);
		if (usage != 0) {
			const MTL::Resource **resources = (const MTL::Resource **)(void *)keyval.value.ptr();
			p_enc->useResources(resources, keyval.value.size(), usage);
		}
	}

	// Keep the keys for now and clear the vectors to reduce churn.
	for (KeyValue<StageResourceUsage, ResourceVector> &v : _current) {
		v.value.clear();
	}
}

void ResourceTracker::reset() {
	// Keep the keys for now, as they are likely to be used repeatedly.
	for (KeyValue<MTL::Resource *, ResourceUsageEntry> &v : _previous) {
		if (v.value.usage == ResourceUnused) {
			v.value.unused++;
			if (v.value.unused >= RESOURCE_UNUSED_CLEANUP_COUNT) {
				_scratch.push_back(v.key);
			}
		} else {
			v.value = ResourceUnused;
			v.value.unused = 0;
		}
	}

	// Clear up resources that weren't used for the last pass.
	for (MTL::Resource *res : _scratch) {
		_previous.erase(res);
	}
	_scratch.clear();
}

void MDCommandBuffer::_render_bind_uniform_sets() {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);
	if (!render.dirty.has_flag(RenderState::DIRTY_UNIFORMS)) {
		return;
	}

	render.dirty.clear_flag(RenderState::DIRTY_UNIFORMS);
	uint64_t set_uniforms = render.uniform_set_mask;
	render.uniform_set_mask = 0;

	MDRenderShader *shader = render.pipeline->shader;
	const uint32_t dynamic_offsets = render.dynamic_offsets;

	while (set_uniforms != 0) {
		// Find the index of the next set bit.
		uint32_t index = (uint32_t)__builtin_ctzll(set_uniforms);
		// Clear the set bit.
		set_uniforms &= (set_uniforms - 1);
		MDUniformSet *set = render.uniform_sets[index];
		if (set == nullptr || index >= (uint32_t)shader->sets.size()) {
			continue;
		}
		if (shader->uses_argument_buffers) {
			_bind_uniforms_argument_buffers(set, shader, index, dynamic_offsets);
		} else {
			DirectEncoder de(render.encoder.get(), binding_cache, DirectEncoder::RENDER);
			_bind_uniforms_direct(set, shader, de, index, dynamic_offsets);
		}
	}
}

void MDCommandBuffer::render_begin_pass(RDD::RenderPassID p_render_pass, RDD::FramebufferID p_frameBuffer, RDD::CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RDD::RenderPassClearValue> p_clear_values) {
	DEV_ASSERT(command_buffer());
	end();

	MDRenderPass *pass = (MDRenderPass *)(p_render_pass.id);
	MDFrameBuffer *fb = (MDFrameBuffer *)(p_frameBuffer.id);

	type = MDCommandBufferStateType::Render;
	render.pass = pass;
	render.current_subpass = nullptr;
	render.render_area = p_rect;
	render.clear_values.resize(p_clear_values.size());
	for (uint32_t i = 0; i < p_clear_values.size(); i++) {
		render.clear_values[i] = p_clear_values[i];
	}
	render.is_rendering_entire_area = (p_rect.position == Point2i(0, 0)) && p_rect.size == fb->size;
	render.frameBuffer = fb;
	render_next_subpass();
}

void MDCommandBuffer::render_next_subpass() {
	DEV_ASSERT(command_buffer());

	MDSubpass *prev_subpass = render.current_subpass;
	if (prev_subpass != nullptr) {
		_end_render_pass();
		// The closed encoder updated F_cur, and this subpass depends on it.
		_fence_wait_current_level = true;
	}

	render.current_subpass = (prev_subpass == nullptr)
			? &render.pass->subpasses[0]
			: prev_subpass + 1;

	const MDFrameBuffer &fb = *render.frameBuffer;
	const MDRenderPass &pass = *render.pass;
	const MDSubpass &subpass = render.get_subpass();

	NS::SharedPtr<MTL::RenderPassDescriptor> desc = NS::TransferPtr(MTL::RenderPassDescriptor::alloc()->init());

	if (subpass.view_count > 1) {
		desc->setRenderTargetArrayLength(subpass.view_count);
	}

	PixelFormats &pf = device_driver->get_pixel_formats();

	uint32_t attachmentCount = 0;
	for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
		uint32_t idx = subpass.color_references[i].attachment;
		if (idx == RDD::AttachmentReference::UNUSED) {
			continue;
		}

		attachmentCount += 1;
		MTL::RenderPassColorAttachmentDescriptor *ca = desc->colorAttachments()->object(i);

		uint32_t resolveIdx = subpass.resolve_references.is_empty() ? RDD::AttachmentReference::UNUSED : subpass.resolve_references[i].attachment;
		bool has_resolve = resolveIdx != RDD::AttachmentReference::UNUSED;
		bool can_resolve = true;
		if (resolveIdx != RDD::AttachmentReference::UNUSED) {
			MTL::Texture *resolve_tex = fb.get_texture(resolveIdx);
			can_resolve = flags::all(pf.getCapabilities(resolve_tex->pixelFormat()), kMTLFmtCapsResolve);
			if (can_resolve) {
				ca->setResolveTexture(resolve_tex);
			} else {
				CRASH_NOW_MSG("unimplemented: using a texture format that is not supported for resolve");
			}
		}

		const MDAttachment &attachment = pass.attachments[idx];

		MTL::Texture *tex = fb.get_texture(idx);
		ERR_FAIL_NULL_MSG(tex, "Frame buffer color texture is null.");

		if ((attachment.type & MDAttachmentType::Color)) {
			if (attachment.configureDescriptor(ca, pf, subpass, tex, render.is_rendering_entire_area, has_resolve, can_resolve, false)) {
				Color clearColor = render.clear_values[idx].color;
				ca->setClearColor(MTL::ClearColor(clearColor.r, clearColor.g, clearColor.b, clearColor.a));
			}
		}
	}

	if (subpass.depth_stencil_reference.attachment != RDD::AttachmentReference::UNUSED) {
		attachmentCount += 1;
		uint32_t idx = subpass.depth_stencil_reference.attachment;
		const MDAttachment &attachment = pass.attachments[idx];
		MTL::Texture *tex = fb.get_texture(idx);
		ERR_FAIL_NULL_MSG(tex, "Frame buffer depth / stencil texture is null.");
		if (attachment.type & MDAttachmentType::Depth) {
			MTL::RenderPassDepthAttachmentDescriptor *da = desc->depthAttachment();

			uint32_t resolveIdx = subpass.depth_resolve_reference.attachment;
			bool has_resolve = resolveIdx != RDD::AttachmentReference::UNUSED;
			bool can_resolve = true;
			if (has_resolve) {
				MTL::Texture *resolve_tex = fb.get_texture(resolveIdx);
				can_resolve = flags::all(pf.getCapabilities(resolve_tex->pixelFormat()), kMTLFmtCapsResolve);
				if (can_resolve) {
					da->setResolveTexture(resolve_tex);
				} else {
					CRASH_NOW_MSG("unimplemented: using a texture format that is not supported for resolve");
				}
			}

			if (attachment.configureDescriptor(da, pf, subpass, tex, render.is_rendering_entire_area, has_resolve, can_resolve, false)) {
				da->setClearDepth(render.clear_values[idx].depth);
			}
		}

		if (attachment.type & MDAttachmentType::Stencil) {
			MTL::RenderPassStencilAttachmentDescriptor *sa = desc->stencilAttachment();
			if (attachment.configureDescriptor(sa, pf, subpass, tex, render.is_rendering_entire_area, false, false, true)) {
				sa->setClearStencil(render.clear_values[idx].stencil);
			}
		}
	}

#ifdef DEBUG_ENABLED
	if (profile_active) {
		_profile_render_pass(desc.get());
	}
#endif
	desc->setRasterizationRateMap(fb.rasterization_rate_map);
	desc->setRenderTargetWidth(MAX((NS::UInteger)MIN(render.render_area.position.x + render.render_area.size.width, fb.size.width), 1u));
	desc->setRenderTargetHeight(MAX((NS::UInteger)MIN(render.render_area.position.y + render.render_area.size.height, fb.size.height), 1u));

	if (attachmentCount == 0) {
		// If there are no attachments, delay the creation of the encoder,
		// so we can use a matching sample count for the pipeline, by setting
		// the defaultRasterSampleCount from the pipeline's sample count.
		render.desc = desc;
	} else {
		render.encoder = NS::RetainPtr(command_buffer()->renderCommandEncoder(desc.get()));
		render.clear_arg_buffer_cache();
		render.encoder_raster = MDRenderPipeline::RasterState();
		_encode_residency(render.encoder.get());
		_fence_wait(render.encoder.get());

		if (!render.is_rendering_entire_area) {
			_render_clear_render_area();
		}
		// With a new encoder, all state is dirty.
		render.dirty.set_flag(RenderState::DIRTY_ALL);
	}
}

void MDCommandBuffer::render_draw(uint32_t p_vertex_count,
		uint32_t p_instance_count,
		uint32_t p_base_vertex,
		uint32_t p_first_instance) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);
	ERR_FAIL_NULL_MSG(render.pipeline, "No pipeline set for render command buffer.");

	_render_set_dirty_state();

	const MDSubpass &subpass = render.get_subpass();
	if (subpass.view_count > 1) {
		p_instance_count *= subpass.view_count;
	}

	DEV_ASSERT(render.dirty == 0);

	MTL::RenderCommandEncoder *enc = render.encoder.get();
	enc->drawPrimitives(render.pipeline->raster_state.render_primitive, p_base_vertex, p_vertex_count, p_instance_count, p_first_instance);
}

void MDCommandBuffer::render_bind_vertex_buffers(uint32_t p_binding_count, const RDD::BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);

	render.vertex_buffers.resize(p_binding_count);
	render.vertex_offsets.resize(p_binding_count);

	// Are the existing buffer bindings the same?
	bool same = true;

	// Reverse the buffers, as their bindings are assigned in descending order.
	for (uint32_t i = 0; i < p_binding_count; i += 1) {
		const RenderingDeviceDriverMetal::BufferInfo *buf_info = (const RenderingDeviceDriverMetal::BufferInfo *)p_buffers[p_binding_count - i - 1].id;

		NS::UInteger dynamic_offset = 0;
		if (buf_info->is_dynamic()) {
			const MetalBufferDynamicInfo *dyn_buf = (const MetalBufferDynamicInfo *)buf_info;
			uint64_t frame_idx = p_dynamic_offsets & 0x3;
			p_dynamic_offsets >>= 2;
			dynamic_offset = frame_idx * dyn_buf->size_bytes;
		}
		if (render.vertex_buffers[i] != buf_info->buffer.get()) {
			render.vertex_buffers[i] = buf_info->buffer.get();
			same = false;
		}

		render.vertex_offsets[i] = dynamic_offset + p_offsets[p_binding_count - i - 1];
	}

	if (render.encoder) {
		uint32_t first = device_driver->get_metal_buffer_index_for_vertex_attribute_binding(p_binding_count - 1);
		if (same) {
			NS::UInteger *offset_ptr = render.vertex_offsets.ptr();
			for (uint32_t i = first; i < first + p_binding_count; i++) {
				render.encoder->setVertexBufferOffset(*offset_ptr, i);
				offset_ptr++;
			}
		} else {
			render.encoder->setVertexBuffers(render.vertex_buffers.ptr(), render.vertex_offsets.ptr(), NS::Range(first, p_binding_count));
		}
		render.dirty.clear_flag(RenderState::DIRTY_VERTEX);
	} else {
		render.dirty.set_flag(RenderState::DIRTY_VERTEX);
	}
}

void MDCommandBuffer::render_bind_index_buffer(RDD::BufferID p_buffer, RDD::IndexBufferFormat p_format, uint64_t p_offset) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);

	const RenderingDeviceDriverMetal::BufferInfo *buffer = (const RenderingDeviceDriverMetal::BufferInfo *)p_buffer.id;

	render.index_buffer = buffer->buffer.get();
	render.index_type = p_format == RDD::IndexBufferFormat::INDEX_BUFFER_FORMAT_UINT16 ? MTL::IndexTypeUInt16 : MTL::IndexTypeUInt32;
	render.index_offset = p_offset;
}

void MDCommandBuffer::render_draw_indexed(uint32_t p_index_count,
		uint32_t p_instance_count,
		uint32_t p_first_index,
		int32_t p_vertex_offset,
		uint32_t p_first_instance) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);
	ERR_FAIL_NULL_MSG(render.pipeline, "No pipeline set for render command buffer.");

	_render_set_dirty_state();

	const MDSubpass &subpass = render.get_subpass();
	if (subpass.view_count > 1) {
		p_instance_count *= subpass.view_count;
	}

	MTL::RenderCommandEncoder *enc = render.encoder.get();

	uint32_t index_offset = render.index_offset;
	index_offset += p_first_index * (render.index_type == MTL::IndexTypeUInt16 ? sizeof(uint16_t) : sizeof(uint32_t));

	enc->drawIndexedPrimitives(render.pipeline->raster_state.render_primitive, p_index_count, render.index_type, render.index_buffer, index_offset, p_instance_count, p_vertex_offset, p_first_instance);
}

void MDCommandBuffer::render_draw_indexed_indirect(RDD::BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);
	ERR_FAIL_NULL_MSG(render.pipeline, "No pipeline set for render command buffer.");

	_render_set_dirty_state();

	MTL::RenderCommandEncoder *enc = render.encoder.get();

	const RenderingDeviceDriverMetal::BufferInfo *indirect_buffer = (const RenderingDeviceDriverMetal::BufferInfo *)p_indirect_buffer.id;
	NS::UInteger indirect_offset = p_offset;

	for (uint32_t i = 0; i < p_draw_count; i++) {
		enc->drawIndexedPrimitives(render.pipeline->raster_state.render_primitive, render.index_type, render.index_buffer, 0, indirect_buffer->buffer.get(), indirect_offset);
		indirect_offset += p_stride;
	}
}

void MDCommandBuffer::render_draw_indexed_indirect_count(RDD::BufferID p_indirect_buffer, uint64_t p_offset, RDD::BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	ERR_FAIL_MSG("not implemented");
}

void MDCommandBuffer::render_draw_indirect(RDD::BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);
	ERR_FAIL_NULL_MSG(render.pipeline, "No pipeline set for render command buffer.");

	_render_set_dirty_state();

	MTL::RenderCommandEncoder *enc = render.encoder.get();

	const RenderingDeviceDriverMetal::BufferInfo *indirect_buffer = (const RenderingDeviceDriverMetal::BufferInfo *)p_indirect_buffer.id;
	NS::UInteger indirect_offset = p_offset;

	for (uint32_t i = 0; i < p_draw_count; i++) {
		enc->drawPrimitives(render.pipeline->raster_state.render_primitive, indirect_buffer->buffer.get(), indirect_offset);
		indirect_offset += p_stride;
	}
}

void MDCommandBuffer::render_draw_indirect_count(RDD::BufferID p_indirect_buffer, uint64_t p_offset, RDD::BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	ERR_FAIL_MSG("not implemented");
}

void MDCommandBuffer::render_end_pass() {
	DEV_ASSERT(type == MDCommandBufferStateType::Render);

	_pop_active_encoder_labels();
	_fence_update(render.encoder.get());
	render.end_encoding();
	render.reset();
	reset();
}

#pragma mark - RenderState

void MDCommandBuffer::RenderState::reset() {
	clear_arg_buffer_cache();
	encoder_raster = MDRenderPipeline::RasterState();
	pass = nullptr;
	frameBuffer = nullptr;
	pipeline = nullptr;
	current_subpass = nullptr;
	render_area = {};
	is_rendering_entire_area = false;
	desc.reset();
	encoder.reset();
	index_buffer = nullptr;
	index_type = MTL::IndexTypeUInt16;
	dirty = DIRTY_NONE;
	uniform_sets.clear();
	dynamic_offsets = 0;
	uniform_set_mask = 0;
	clear_values.clear();
	viewports.clear();
	scissors.clear();
	blend_constants.reset();
	bzero(vertex_buffers.ptr(), sizeof(MTL::Buffer *) * vertex_buffers.size());
	vertex_buffers.clear();
	bzero(vertex_offsets.ptr(), sizeof(NS::UInteger) * vertex_offsets.size());
	vertex_offsets.clear();
	resource_tracker.reset();
}

void MDCommandBuffer::RenderState::end_encoding() {
	if (!encoder) {
		return;
	}

	encoder->endEncoding();
	encoder.reset();
}

#pragma mark - ComputeState

void MDCommandBuffer::ComputeState::end_encoding() {
	if (!encoder) {
		return;
	}

	encoder->endEncoding();
	encoder.reset();
}

#pragma mark - Compute

#ifdef DEBUG_ENABLED
bool MDCommandBuffer::_reserve_samples(uint32_t p_count) {
	const uint32_t capacity = profile_capacity(trace_segments.is_empty());
	if (profile_unavailable) {
		return false;
	}
	if (profile_next + p_count > capacity) {
		WARN_PRINT_ONCE("Metal profiling sample capacity exceeded.");
		return false;
	}
	if (!profile_samples) {
		MTL::Device *device = command_buffer()->device();
		if (!device->supportsCounterSampling(MTL::CounterSamplingPointAtStageBoundary)) {
			profile_unavailable = true;
			return false;
		}
		QueryPool *pool = QueryPool::create(device, capacity);
		if (!pool) {
			profile_unavailable = true;
			return false;
		}
		profile_samples = NS::RetainPtr(pool->get_sample_buffer());
		memdelete(pool);
	}
	return true;
}

void MDCommandBuffer::_profile_render_pass(MTL::RenderPassDescriptor *p_desc) {
	if (!_reserve_samples(4)) {
		return;
	}
	profile_passes.push_back({ profile_next, true, profile_labels.is_empty() ? String() : profile_labels[profile_labels.size() - 1] });
	MTL::RenderPassSampleBufferAttachmentDescriptor *attachment = p_desc->sampleBufferAttachments()->object(0);
	attachment->setSampleBuffer(profile_samples.get());
	attachment->setStartOfVertexSampleIndex(profile_next++);
	attachment->setEndOfVertexSampleIndex(profile_next++);
	attachment->setStartOfFragmentSampleIndex(profile_next++);
	attachment->setEndOfFragmentSampleIndex(profile_next++);
}

void MDCommandBuffer::_finish_pass_profile() {
	auto samples = profile_samples;
	const Vector<PassSample> passes = profile_passes;
	const uint32_t count = profile_next;
	profile_passes.clear();
	commandBuffer->addCompletedHandler([samples, passes, count](MTL::CommandBuffer *p_cb) {
		if (p_cb->status() != MTL::CommandBufferStatusCompleted) {
			return;
		}
		NS::Data *data = samples->resolveCounterRange(NS::Range::Make(0, count));
		if (!data || data->length() < count * sizeof(MTL::CounterResultTimestamp)) {
			return;
		}
		const auto *timestamps = static_cast<const MTL::CounterResultTimestamp *>(data->bytes());
		for (const PassSample &pass : passes) {
			for (uint32_t stage = 0; stage < (pass.render ? 2u : 1u); stage++) {
				const uint32_t slot = pass.index + 2 * stage;
				const uint64_t start = timestamps[slot].timestamp;
				const uint64_t end = timestamps[slot + 1].timestamp;
				if (start && start != COUNTER_ERROR_VALUE && end != COUNTER_ERROR_VALUE && end > start) {
					const char *name = pass.render ? (stage == 0 ? "vertex" : "fragment") : pass.stage;
					fprintf(stderr, "METAL_PASS cb=%.9f slot=%u stage=%s start=%llu duration=%llu label=%s\n", p_cb->GPUStartTime(), slot, name, (unsigned long long)start, (unsigned long long)(end - start), pass.label.utf8().get_data());
				}
			}
		}
	});
}

MTL::ComputeCommandEncoder *MDCommandBuffer::_profile_compute_encoder() {
	const bool trace = profile_trace_enabled();
	profile_pending = false;
	if ((!trace && !profile_active) || !_reserve_samples(2)) {
		return nullptr;
	}
	NS::SharedPtr<MTL::ComputePassDescriptor> desc = NS::TransferPtr(MTL::ComputePassDescriptor::alloc()->init());
	desc->setDispatchType(MTL::DispatchTypeConcurrent);
	MTL::ComputePassSampleBufferAttachmentDescriptor *attachment = desc->sampleBufferAttachments()->object(0);
	attachment->setSampleBuffer(profile_samples.get());
	attachment->setStartOfEncoderSampleIndex(profile_next);
	attachment->setEndOfEncoderSampleIndex(profile_next + 1);
	MTL::ComputeCommandEncoder *encoder = command_buffer()->computeCommandEncoder(desc.get());
	if (!encoder) {
		// The fallback encoder has no counters. Leave both slots available.
		return nullptr;
	}
	if (profile_active) {
		profile_passes.push_back({ profile_next, false, profile_labels.is_empty() ? String() : profile_labels[profile_labels.size() - 1] });
	}
	profile_next += 2;
	profile_pending = trace;
	return encoder;
}

// Debug-only snapshot of two 8-row bands per strip. Blit after the trace
// encoder ends, before shading overwrites the same wavefront records. No
// shader edits, queue-wide wait or CPU access to in-flight allocations.
static void _profile_hit_tiles(MTL::CommandBuffer *p_command, MTL::Buffer *p_paths, MTL::Buffer *p_materials, uint32_t p_width, uint32_t p_height, uint32_t p_bounce, uint32_t p_row) {
	// scene_raytracing_compute.glsl WavefrontPath and RT_MaterialData, std430.
	constexpr uint32_t path_words = 20, material_words = 28;
	constexpr uint32_t bands = 2, side = 8;
	const uint64_t line = uint64_t(p_width) * path_words * sizeof(uint32_t);
	const uint64_t material_bytes = p_materials->length();
	if (p_width < side || p_height < bands * side || line > p_paths->length() / p_height || material_bytes < material_words * sizeof(uint32_t)) {
		return;
	}
	const uint64_t path_bytes = line * bands * side;
	// Refuse oversized captures even if a different shader reuses these slots.
	if (material_bytes > 32 * 1024 * 1024 || path_bytes > 16 * 1024 * 1024) {
		return;
	}
	auto data = NS::TransferPtr(p_command->device()->newBuffer(path_bytes + material_bytes, MTL::ResourceStorageModeShared));
	if (!data) {
		return;
	}
	MTL::BlitCommandEncoder *blit = p_command->blitCommandEncoder();
	for (uint32_t band = 0; band < bands; band++) {
		const uint32_t offset = ((band * 2 + 1) * (p_height / side) / (2 * bands)) * side;
		blit->copyFromBuffer(p_paths, line * offset, data.get(), line * band * side, line * side);
	}
	blit->copyFromBuffer(p_materials, 0, data.get(), path_bytes, material_bytes);
	blit->endEncoding();
	p_command->addCompletedHandler([data, p_width, p_bounce, p_row, path_bytes, material_bytes](MTL::CommandBuffer *p_cb) {
		if (p_cb->status() != MTL::CommandBufferStatusCompleted) {
			return;
		}
		const auto *paths = static_cast<const uint32_t *>(data->contents());
		const auto *materials = paths + path_bytes / sizeof(uint32_t);
		uint32_t tiles = 0, live = 0, hits = 0, invalid = 0, sparse = 0, occupied = 0;
		uint32_t geometries = 0, ids = 0, shaders = 0, albedos = 0;
		for (uint32_t band = 0; band < bands; band++) {
			for (uint32_t x = 0; x + side <= p_width; x += side) {
				uint32_t keys[4][side * side];
				uint32_t n = 0, active = 0;
				for (uint32_t y = 0; y < side; ++y) {
					for (uint32_t i = 0; i < side; ++i) {
						const uint32_t *record = paths + ((band * side + y) * p_width + x + i) * path_words;
						const uint32_t state = record[11];
						if (state == 0) {
							continue;
						}
						active++;
						if (state == 2) {
							continue;
						}
						const uint32_t geometry = record[16];
						if ((state != 3 && state != 4) || geometry >= material_bytes / (material_words * sizeof(uint32_t))) {
							invalid++;
							continue;
						}
						const uint32_t *material = materials + geometry * material_words;
						keys[0][n] = geometry;
						keys[1][n] = material[26]; // material_id.
						keys[2][n] = material[25]; // dispatch_index.
						keys[3][n] = material[0]; // albedo slot, zero includes the default.
						n++;
					}
				}
				auto distinct = [n](uint32_t *p_values) -> uint32_t {
					std::sort(p_values, p_values + n);
					return std::unique(p_values, p_values + n) - p_values;
				};
				tiles++;
				sparse += active > 0 && active <= 32;
				occupied += n > 0;
				live += active;
				hits += n;
				geometries += distinct(keys[0]);
				ids += distinct(keys[1]);
				shaders += distinct(keys[2]);
				albedos += distinct(keys[3]);
			}
		}
		fprintf(stderr, "METAL_RT_HITS bounce=%u row=%u tiles=%u occupied=%u sparse=%u live=%u hits=%u geometry=%u material=%u shader=%u albedo=%u invalid=%u\n",
				p_bounce, p_row, tiles, occupied, sparse, live, hits, geometries, ids, shaders, albedos, invalid);
	});
}

// The wavefront renderer records a separate list per trace and per shade.
// Limit snapshots to that layout and native tracking. Count allocations
// once even if the same BLAS, texture view or address also occurs elsewhere.
void MDCommandBuffer::_profile_trace_resources() {
	HashSet<MTL::Resource *> seen;
	uint64_t textures = 0, buffers = 0, structures = 0, address_only = 0;
	uint32_t roots = 0, blases = 0, blas_refs = 0, address_count = 0, address_new = 0, instances = 0;
	MTL::Buffer *materials = nullptr;
	MTL::Buffer *paths = nullptr;
	auto add = [&](MTL::Resource *p_resource, uint64_t &r_bytes) {
		if (!p_resource || seen.has(p_resource)) {
			return false;
		}
		seen.insert(p_resource);
		r_bytes += p_resource->allocatedSize();
		return true;
	};
	for (MDUniformSet *set : compute.uniform_sets) {
		if (!set) {
			continue;
		}
		add(set->arg_buffer.buffer.get(), buffers);
		for (const RDD::BoundUniform &u : set->uniforms) {
			if (u.ids.is_empty()) {
				continue;
			}
			switch (u.type) {
				case RDD::UNIFORM_TYPE_TEXTURE:
				case RDD::UNIFORM_TYPE_IMAGE:
				case RDD::UNIFORM_TYPE_INPUT_ATTACHMENT:
				case RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
					const bool paired = u.type == RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
					for (uint32_t i = paired ? 1 : 0; i < u.ids.size(); i += paired ? 2 : 1) {
						MTL::Texture *tex = rid::get<RDM::TextureInfo>(u.ids[i])->texture.get();
						while (tex->parentTexture()) {
							tex = tex->parentTexture();
						}
						if (tex->buffer()) {
							add(tex->buffer(), buffers);
						} else if (add(tex, textures)) {
							roots++;
						}
					}
				} break;
				case RDD::UNIFORM_TYPE_UNIFORM_BUFFER:
				case RDD::UNIFORM_TYPE_STORAGE_BUFFER: {
					MTL::Buffer *buffer = rid::get<RDM::BufferInfo>(u.ids[0])->buffer.get();
					add(buffer, buffers);
					if (set == compute.uniform_sets[0] && u.type == RDD::UNIFORM_TYPE_STORAGE_BUFFER) {
						if (u.binding == 34) {
							paths = buffer;
						} else if (u.binding == 5) {
							materials = buffer;
						}
					}
				} break;
				case RDD::UNIFORM_TYPE_ACCELERATION_STRUCTURE: {
					const auto *as = rid::get<MDAccelerationStructure>(u.ids[0]);
					if (add(as->accel.get(), structures) && as->type == MDAccelerationStructure::Type::TLAS) {
						instances += static_cast<MTL::InstanceAccelerationStructureDescriptor *>(as->descriptor.get())->instanceCount();
					}
					for (auto *blas : as->resident_blases) {
						blas_refs++;
						blases += add(blas, structures);
					}
				} break;
				default:
					break;
			}
		}
	}
	{
		MutexLock lock(device_driver->bda_residency_mutex);
		address_count = device_driver->bda_buffers.size();
		for (MTL::Resource *resource : device_driver->bda_buffers) {
			address_new += add(resource, address_only);
		}
	}
	const TraceSnapshot &shot = trace_snapshot;
	fprintf(stderr, "METAL_RT_RESOURCES trace=%u bounce=%u row=%u roots=%u textures=%llu buffers=%llu instances=%u blas_refs=%u blases=%u structures=%llu addresses=%u additional=%u address_bytes=%llu total=%llu\n",
			unsigned(shot.intersection), shot.bounce, shot.row, roots, (unsigned long long)textures, (unsigned long long)buffers, instances, blas_refs, blases, (unsigned long long)structures, address_count, address_new, (unsigned long long)address_only, (unsigned long long)(textures + buffers + structures + address_only));
	if (shot.intersection && shot.hits && paths && materials) {
		_profile_hit_tiles(command_buffer(), paths, materials, shot.width, shot.height, shot.bounce, shot.row);
	}
}

void MDCommandBuffer::_profile_trace_encoder(uint32_t p_width, uint32_t p_height) {
	if (!profile_pending) {
		return;
	}
	profile_pending = false;
	const uint32_t index = profile_next - 2;
	auto samples = profile_samples;
	const bool first = trace_segments.size() == (build_segment ? 1u : 0u);
	command_buffer()->addCompletedHandler([samples, index, p_width, p_height, first](MTL::CommandBuffer *p_cb) {
		if (p_cb->status() != MTL::CommandBufferStatusCompleted) {
			return;
		}
		NS::Data *data = samples->resolveCounterRange(NS::Range::Make(index, 2));
		if (!data || data->length() < 2 * sizeof(MTL::CounterResultTimestamp)) {
			return;
		}
		const auto *pair = static_cast<const MTL::CounterResultTimestamp *>(data->bytes());
		const uint64_t start = pair[0].timestamp;
		const uint64_t end = pair[1].timestamp;
		if (start != COUNTER_ERROR_VALUE && end != COUNTER_ERROR_VALUE && end > start) {
			if (first) {
				fprintf(stderr, "METAL_RT_FIRST cb_ns=%llu-%llu slot=%u trace_ns=%llu-%llu\n",
						(unsigned long long)(p_cb->GPUStartTime() * 1e9), (unsigned long long)(p_cb->GPUEndTime() * 1e9),
						index, (unsigned long long)start, (unsigned long long)end);
			}
			fprintf(stderr, "METAL_RT_ENCODER size=%ux%u slot=%u start=%llu duration=%llu\n", p_width, p_height, index, (unsigned long long)start, (unsigned long long)(end - start));
		}
	});
}
#endif

void MDCommandBuffer::_segment_trace_work() {
	// Native resource tracking orders dependent encoders on this queue.
	// Keep explicit level fences and cross-queue events on their existing path.
	// Limit outstanding buffers so recording cannot exhaust the queue pool.
	if (sync_mode != RDM::SyncMode::HazardTracking || trace_segments.size() >= 16u + uint32_t(build_segment)) {
		return;
	}
	static const bool enabled = OS::get_singleton()->get_environment("GODOT_MTL_RT_WAVEFRONT") != "0" &&
			OS::get_singleton()->get_environment("GODOT_MTL_RT_SEGMENTS") != "0";
	if (!enabled) {
		return;
	}

	DEV_ASSERT(type == MDCommandBufferStateType::None);
	for (uint32_t i = 0; i < command_labels.size(); i++) {
		commandBuffer->popDebugGroup();
	}
#ifdef DEBUG_ENABLED
	if (!profile_passes.is_empty()) {
		_finish_pass_profile();
	}
	profile_samples.reset();
	profile_next = 0;
	static const bool reported = []() {
		print_line("METAL_RT_SEGMENTS=active");
		return true;
	}();
	(void)reported;
#endif
	trace_segments.push_back(commandBuffer);
	commandBuffer.reset();
	trace_invocations = 0;
	for (const auto &label : command_labels) {
		command_buffer()->pushDebugGroup(label.get());
	}
}

void MDCommandBuffer::begin_raytracing_pass() {
	// Separate setup (uploads, BLAS and TLAS) from the first shader's
	// indirect resources. Keep queue ordering, the submission window and
	// frame fence. Never split a live encoder or a refit-only steady frame.
	static const bool split = OS::get_singleton()->get_environment("GODOT_MTL_RT_SPLIT_BUILD") == "1";
	if (split && blas_builds && trace_segments.is_empty() && !trace_invocations && commandBuffer) {
		end();
		_segment_trace_work();
		build_segment = !trace_segments.is_empty();
	}
	compute_begin_pass();
}

void MDCommandBuffer::compute_begin_pass() {
	ERR_FAIL_COND_MSG(type == MDCommandBufferStateType::Render, "Compute pass cannot begin while a render pass is active.");

	if (type == MDCommandBufferStateType::InlineRender) {
		_end_inline_render();
	} else if (type == MDCommandBufferStateType::Blit) {
		_end_blit();
	} else if (type == MDCommandBufferStateType::AccelerationStructure) {
		_end_refit();
	}

	// Split only between completed lists, never inside an encoder. The
	// thresholds are work estimates, independent of the output resolution.
#ifdef DEBUG_ENABLED
	// Exercise the same boundaries on the 64 x 64 validation fixtures.
	static const uint64_t trace_budget = OS::get_singleton()->get_environment("GODOT_MTL_RT_SEGMENTS") == "force" ? 1 : 1000000;
#else
	constexpr uint64_t trace_budget = 1000000;
#endif
	if (trace_invocations >= trace_budget && type == MDCommandBufferStateType::None) {
		_segment_trace_work();
	}
	type = MDCommandBufferStateType::Compute;
	if (!compute.encoder) {
		MTL::ComputeCommandEncoder *encoder = nullptr;
#ifdef DEBUG_ENABLED
		encoder = _profile_compute_encoder();
#endif
		compute.encoder = NS::RetainPtr(encoder ? encoder : command_buffer()->computeCommandEncoder(MTL::DispatchTypeConcurrent));
		_encode_residency(compute.encoder.get());
		_fence_wait(compute.encoder.get());
	}
}

void MDCommandBuffer::compute_end_pass() {
	if (type == MDCommandBufferStateType::Compute) {
		_end_compute_dispatch();
	}
}

void MDCommandBuffer::_compute_set_dirty_state() {
	if (compute.dirty.has_flag(ComputeState::DIRTY_PIPELINE)) {
		if (!compute.encoder) {
			compute.encoder = NS::RetainPtr(command_buffer()->computeCommandEncoder(MTL::DispatchTypeConcurrent));
			_encode_residency(compute.encoder.get());
			_fence_wait(compute.encoder.get());
		}
		MTL::ComputePipelineState *pipeline_state = compute.pipeline->get_compute_pipeline_state();
		DEV_ASSERT(pipeline_state != nullptr);
		compute.encoder->setComputePipelineState(pipeline_state);
	}

	_compute_bind_uniform_sets();

	if (compute.dirty.has_flag(ComputeState::DIRTY_PUSH)) {
		if (push_constant_binding.has(RDD::SHADER_STAGE_COMPUTE)) {
			uint32_t slot = push_constant_binding.get_binding();
			compute.encoder->setBytes(push_constant_data, push_constant_data_len, slot);
			binding_cache.invalidate_buffer(slot);
		}
	}

	compute.resource_tracker.encode(compute.encoder.get());

	compute.dirty.clear();
}

void MDCommandBuffer::_compute_bind_uniform_sets() {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);
	if (!compute.dirty.has_flag(ComputeState::DIRTY_UNIFORMS)) {
		return;
	}

	compute.dirty.clear_flag(ComputeState::DIRTY_UNIFORMS);
	uint64_t set_uniforms = compute.uniform_set_mask;
	compute.uniform_set_mask = 0;

	MDShader *shader = compute.pipeline->get_compute_shader();
	DEV_ASSERT(shader != nullptr);
	const uint32_t dynamic_offsets = compute.dynamic_offsets;

	while (set_uniforms != 0) {
		// Find the index of the next set bit.
		uint32_t index = (uint32_t)__builtin_ctzll(set_uniforms);
		// Clear the set bit.
		set_uniforms &= (set_uniforms - 1);
		MDUniformSet *set = compute.uniform_sets[index];
		if (set == nullptr || index >= (uint32_t)shader->sets.size()) {
			continue;
		}
		if (shader->uses_argument_buffers) {
			_bind_uniforms_argument_buffers_compute(set, shader, index, dynamic_offsets);
		} else {
			DirectEncoder de(compute.encoder.get(), binding_cache, DirectEncoder::COMPUTE);
			_bind_uniforms_direct(set, shader, de, index, dynamic_offsets);
		}
	}
}

void MDCommandBuffer::ComputeState::reset() {
	pipeline = nullptr;
	encoder.reset();
	dirty = DIRTY_NONE;
	uniform_sets.clear();
	dynamic_offsets = 0;
	uniform_set_mask = 0;
	resource_tracker.reset();
}

void MDCommandBuffer::compute_bind_uniform_sets(VectorView<RDD::UniformSetID> p_uniform_sets, RDD::ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);

	if (uint32_t new_size = p_first_set_index + p_set_count; compute.uniform_sets.size() < new_size) {
		uint32_t s = compute.uniform_sets.size();
		compute.uniform_sets.resize(new_size);
		// Set intermediate values to null.
		std::fill(&compute.uniform_sets[s], compute.uniform_sets.end().operator->(), nullptr);
	}

	const MDShader *shader = (const MDShader *)p_shader.id;
	DynamicOffsetLayout layout = shader->dynamic_offset_layout;

	// Clear bits for sets being bound, then OR new values.
	for (uint32_t i = 0; i < p_set_count && compute.dynamic_offsets != 0; i++) {
		uint32_t set_index = p_first_set_index + i;
		uint32_t count = layout.get_count(set_index);
		if (count > 0) {
			uint32_t shift = layout.get_offset_index_shift(set_index);
			uint32_t mask = ((1u << (count * 4u)) - 1u) << shift;
			compute.dynamic_offsets &= ~mask; // Clear this set's bits
		}
	}
	compute.dynamic_offsets |= p_dynamic_offsets;

	for (size_t i = 0; i < p_set_count; ++i) {
		MDUniformSet *set = (MDUniformSet *)(p_uniform_sets[i].id);

		uint32_t index = p_first_set_index + i;
		if (compute.uniform_sets[index] != set || layout.get_count(index) > 0) {
			compute.dirty.set_flag(ComputeState::DIRTY_UNIFORMS);
			compute.uniform_set_mask |= 1ULL << index;
			compute.uniform_sets[index] = set;
		}
	}
}

void MDCommandBuffer::compute_dispatch(uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);

	_compute_set_dirty_state();

	MTL::Size size = MTL::Size(p_x_groups, p_y_groups, p_z_groups);

	MTL::ComputeCommandEncoder *enc = compute.encoder.get();
	enc->dispatchThreadgroups(size, compute.pipeline->get_threads_per_threadgroup());
}

void MDCommandBuffer::trace_rays(uint32_t p_width, uint32_t p_height, uint32_t p_depth) {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);
	ERR_FAIL_NULL_MSG(compute.pipeline, "No pipeline is bound for the Metal trace-rays dispatch.");
	ERR_FAIL_COND_MSG(compute.pipeline->type != MDPipelineType::Raytracing, "The bound Metal pipeline is not a raytracing pipeline.");
	MDRaytracingPipeline *pipeline = static_cast<MDRaytracingPipeline *>(compute.pipeline);
	ERR_FAIL_COND_MSG(!pipeline->uses_compute_lane, "The bound Metal raytracing pipeline carries no re-expressed compute kernel; only PATH_TRACER compute-lane pipelines can be dispatched.");
	ERR_FAIL_COND_MSG(p_width == 0 || p_height == 0 || p_depth == 0, "The Metal trace-rays dimensions must be non-zero.");

	trace_invocations += uint64_t(p_width) * p_height * p_depth;
	_compute_set_dirty_state();

	MTL::ComputePipelineState *override_state = nullptr;
	MTL::IntersectionFunctionTable *table = pipeline->intersection_function_table.get();
	bool dedicated = pipeline->dedicated_secondary.get() != nullptr;
	bool grouped = pipeline->grouped_shade.get() != nullptr;
#ifdef DEBUG_ENABLED
	if (grouped && OS::get_singleton()->get_environment("GODOT_MTL_RT_REFERENCE_SHADE") == "1") {
		grouped = false;
	}
	if (pipeline->secondary_reference) {
		const String reference = OS::get_singleton()->get_environment("GODOT_MTL_RT_REFERENCE_SECONDARY");
		if (reference == "1") {
			override_state = pipeline->secondary_reference.get();
			table = nullptr;
		}
		dedicated = dedicated && reference != "1" && reference != "2";
	}
#endif
	// Only override the original pipeline for the verified strip layout.
	// Primary shading can use native shadows but keeps its original order.
	MTL::Size local = pipeline->get_threads_per_threadgroup();
	if ((dedicated || grouped) && p_depth == 1 && push_constant_data_len == 4 * sizeof(uint32_t)) {
		uint32_t dispatch[4];
		memcpy(dispatch, push_constant_data, sizeof(dispatch));
		const bool secondary = dispatch[0] != 0;
		if (dispatch[2] == p_height && (secondary || (grouped && pipeline->grouped_table))) {
			if (grouped) {
				override_state = pipeline->grouped_shade.get();
				table = pipeline->grouped_table.get();
				if (secondary) {
					constexpr uint32_t side = MetalRTShaderLowering::GROUPED_SHADE_SIDE;
					local = MTL::Size(side, side, 1);
				}
			} else {
				override_state = pipeline->dedicated_secondary.get();
				table = pipeline->dedicated_table.get();
			}
#ifdef DEBUG_ENABLED
			if (profile_pending && !secondary) {
				fprintf(stderr, "METAL_RT_PRIMARY_SHADOW rows=%u\n", p_height);
			} else if (profile_pending && grouped) {
				fprintf(stderr, "METAL_RT_GROUPED bounce=%u rows=%u\n", dispatch[0], p_height);
			} else if (profile_pending) {
				fprintf(stderr, "METAL_RT_SECONDARY bounce=%u rows=%u\n", dispatch[0], p_height);
			}
#endif
		}
	}
	if (override_state) {
		compute.encoder->setComputePipelineState(override_state);
	}
	if (table) {
		compute.encoder->setIntersectionFunctionTable(table, MDRaytracingPipeline::TRACE_INTERSECTION_TABLE_BUFFER_INDEX);
	}

	MTL::Size groups = MTL::Size(
			(p_width + local.width - 1) / local.width,
			(p_height + local.height - 1) / local.height,
			(p_depth + local.depth - 1) / local.depth);
	compute.encoder->dispatchThreadgroups(groups, local);

	if (override_state) {
		compute.encoder->setComputePipelineState(pipeline->state.get());
	}
#ifdef DEBUG_ENABLED
	static const bool snapshot_enabled = OS::get_singleton()->get_environment("GODOT_MTL_RT_LEDGER") == "1";
	if (snapshot_enabled && sync_mode == RDM::SyncMode::HazardTracking && push_constant_data_len == 4 * sizeof(uint32_t)) {
		const String capture = OS::get_singleton()->get_environment("GODOT_MTL_RT_SNAPSHOT");
		if (capture == "resources" || capture == "hits") {
			uint32_t dispatch[4];
			memcpy(dispatch, push_constant_data, sizeof(dispatch));
			if (dispatch[2] == p_height) {
				trace_snapshot = { trace_snapshot.calls + 1, p_width, p_height, dispatch[0], dispatch[1], table != nullptr, capture == "hits" };
			}
		}
	}
	_profile_trace_encoder(p_width, p_height);
	// Report the first actual dispatch, not merely device capability. The
	// editor regression runner also verifies the resulting image pair.
	static const bool report_dispatch = []() {
		if (OS::get_singleton()->get_environment("GODOT_MRT_EDITOR_CAPTURE") == "1") {
			print_line("METAL_RT_EDITOR_ROUTE=compute_ray_query");
		}
		return true;
	}();
	(void)report_dispatch;
#endif
}

void MDCommandBuffer::compute_dispatch_indirect(RDD::BufferID p_indirect_buffer, uint64_t p_offset) {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);

	_compute_set_dirty_state();

	const RenderingDeviceDriverMetal::BufferInfo *indirectBuffer = (const RenderingDeviceDriverMetal::BufferInfo *)p_indirect_buffer.id;

	MTL::ComputeCommandEncoder *enc = compute.encoder.get();
	enc->dispatchThreadgroups(indirectBuffer->buffer.get(), p_offset, compute.pipeline->get_threads_per_threadgroup());
}

#pragma mark - Acceleration Structure Commands

MTL::AccelerationStructureCommandEncoder *MDCommandBuffer::_acceleration_encoder(const char *p_stage) {
#ifdef DEBUG_ENABLED
	if (__builtin_available(macOS 13.0, iOS 16.0, tvOS 16.0, visionOS 1.0, *)) {
		return _profile_aux_encoder<MTL::AccelerationStructurePassDescriptor>(p_stage, [this](MTL::AccelerationStructurePassDescriptor *p_desc) {
			return p_desc ? command_buffer()->accelerationStructureCommandEncoder(p_desc) : command_buffer()->accelerationStructureCommandEncoder();
		});
	}
#endif
	return command_buffer()->accelerationStructureCommandEncoder();
}

void MDCommandBuffer::acceleration_structure_build(MDAccelerationStructure *p_acceleration_structure, MTL::Buffer *p_scratch_buffer) {
	DEV_ASSERT(command_buffer() != nullptr);
	end();

	MTL::CommandBuffer *metal_command_buffer = command_buffer();
	NS::SharedPtr<MTL::AccelerationStructureCommandEncoder> encoder = NS::RetainPtr(_acceleration_encoder(p_acceleration_structure->type == MDAccelerationStructure::Type::BLAS ? "blas" : "tlas"));
	const uint64_t generation = p_acceleration_structure->encode_build(encoder.get(), p_scratch_buffer);
	if (p_acceleration_structure->type == MDAccelerationStructure::Type::BLAS) {
		blas_builds++;
	}
	encoder->endEncoding();
	auto completion_state = p_acceleration_structure->completion_state;
	metal_command_buffer->addCompletedHandler([completion_state, generation](MTL::CommandBuffer *p_command_buffer) {
		if (p_command_buffer->status() == MTL::CommandBufferStatusCompleted) {
			completion_state->completed_build.store(generation, std::memory_order_release);
		}
	});

	retain_resource(reinterpret_cast<CFTypeRef>(p_acceleration_structure->descriptor.get()));
	retain_resource(reinterpret_cast<CFTypeRef>(p_acceleration_structure->accel.get()));
	retain_resource(reinterpret_cast<CFTypeRef>(p_scratch_buffer));
	if (p_acceleration_structure->compacted_size_buffer) {
		retain_resource(reinterpret_cast<CFTypeRef>(p_acceleration_structure->compacted_size_buffer.get()));
	}
}

void MDCommandBuffer::acceleration_structure_refit(MDAccelerationStructure *p_acceleration_structure, MTL::Buffer *p_scratch_buffer) {
	DEV_ASSERT(command_buffer() != nullptr);
	// Each BLAS owns its scratch buffer, and the graph never puts two updates of
	// one BLAS in a level, so refits may overlap within a single encoder. Every
	// other command, and the end of the level, closes it.
	if (type != MDCommandBufferStateType::AccelerationStructure) {
		end();
		type = MDCommandBufferStateType::AccelerationStructure;
		refit.encoder = NS::RetainPtr(_acceleration_encoder("refit"));
	}
	p_acceleration_structure->encode_refit(refit.encoder.get(), p_scratch_buffer);

	retain_resource(reinterpret_cast<CFTypeRef>(p_acceleration_structure->descriptor.get()));
	retain_resource(reinterpret_cast<CFTypeRef>(p_acceleration_structure->accel.get()));
	retain_resource(reinterpret_cast<CFTypeRef>(p_scratch_buffer));
}

void MDCommandBuffer::acceleration_structure_compact(MDAccelerationStructure *p_source, MDAccelerationStructure *p_destination) {
	DEV_ASSERT(command_buffer() != nullptr);
	end();

	MTL::CommandBuffer *metal_command_buffer = command_buffer();
	NS::SharedPtr<MTL::AccelerationStructureCommandEncoder> encoder = NS::RetainPtr(_acceleration_encoder("compact"));
	const uint64_t generation = p_source->encode_compact_into(encoder.get(), p_destination);
	encoder->endEncoding();
	auto completion_state = p_destination->completion_state;
	metal_command_buffer->addCompletedHandler([completion_state, generation](MTL::CommandBuffer *p_command_buffer) {
		if (p_command_buffer->status() == MTL::CommandBufferStatusCompleted) {
			completion_state->completed_compaction.store(generation, std::memory_order_release);
		}
	});

	retain_resource(reinterpret_cast<CFTypeRef>(p_source->accel.get()));
	retain_resource(reinterpret_cast<CFTypeRef>(p_destination->accel.get()));
}

void MDCommandBuffer::reset() {
	push_constant_binding = MetalPushConstantBinding();
	push_constant_data_len = 0;
	type = MDCommandBufferStateType::None;
	binding_cache.clear();
}

void MDCommandBuffer::_end_compute_dispatch() {
	DEV_ASSERT(type == MDCommandBufferStateType::Compute);

	_pop_active_encoder_labels();
	_fence_update(compute.encoder.get());
	compute.end_encoding();
#ifdef DEBUG_ENABLED
	if (trace_snapshot.calls == 1) {
		_profile_trace_resources();
	}
	trace_snapshot = {};
#endif
	compute.reset();
	reset();
}

void MDCommandBuffer::_set_inline_render_encoder(MTL::RenderCommandEncoder *p_encoder) {
	DEV_ASSERT(p_encoder != nullptr);
	DEV_ASSERT(!render.encoder);
	DEV_ASSERT(!inline_render.encoder);

	type = MDCommandBufferStateType::InlineRender;
	inline_render.encoder = NS::RetainPtr(p_encoder);
}

void MDCommandBuffer::_end_inline_render() {
	DEV_ASSERT(type == MDCommandBufferStateType::InlineRender);

	_pop_active_encoder_labels();
	_fence_update(inline_render.encoder.get());
	inline_render.encoder->endEncoding();
	inline_render.reset();
	reset();
}

void MDCommandBuffer::_end_blit() {
	DEV_ASSERT(type == MDCommandBufferStateType::Blit);

	_pop_active_encoder_labels();
	_fence_update(blit.encoder.get());
	blit.encoder->endEncoding();
	blit.reset();
	reset();
}

void MDCommandBuffer::_end_refit() {
	DEV_ASSERT(type == MDCommandBufferStateType::AccelerationStructure);

	_pop_active_encoder_labels();
	refit.encoder->endEncoding();
	refit.reset();
	reset();
}

MDComputeShader::MDComputeShader(CharString p_name,
		Vector<UniformSet> p_sets,
		bool p_uses_argument_buffers,
		std::shared_ptr<MDLibrary> p_kernel) :
		MDShader(p_name, p_sets, p_uses_argument_buffers), kernel(std::move(p_kernel)) {
}

MDRenderShader::MDRenderShader(CharString p_name,
		Vector<UniformSet> p_sets,
		bool p_needs_view_mask_buffer,
		bool p_uses_argument_buffers,
		std::shared_ptr<MDLibrary> p_vert, std::shared_ptr<MDLibrary> p_frag) :
		MDShader(p_name, p_sets, p_uses_argument_buffers),
		needs_view_mask_buffer(p_needs_view_mask_buffer),
		vert(std::move(p_vert)),
		frag(std::move(p_frag)) {
}

void DirectEncoder::set(MTL::Texture **p_textures, NS::Range p_range) {
	if (cache.update(p_range, p_textures)) {
		switch (mode) {
			case RENDER: {
				MTL::RenderCommandEncoder *enc = static_cast<MTL::RenderCommandEncoder *>(encoder);
				enc->setVertexTextures(p_textures, p_range);
				enc->setFragmentTextures(p_textures, p_range);
			} break;
			case COMPUTE: {
				MTL::ComputeCommandEncoder *enc = static_cast<MTL::ComputeCommandEncoder *>(encoder);
				enc->setTextures(p_textures, p_range);
			} break;
		}
	}
}

void DirectEncoder::set(MTL::Buffer **p_buffers, const NS::UInteger *p_offsets, NS::Range p_range) {
	if (cache.update(p_range, p_buffers, p_offsets)) {
		switch (mode) {
			case RENDER: {
				MTL::RenderCommandEncoder *enc = static_cast<MTL::RenderCommandEncoder *>(encoder);
				enc->setVertexBuffers(p_buffers, p_offsets, p_range);
				enc->setFragmentBuffers(p_buffers, p_offsets, p_range);
			} break;
			case COMPUTE: {
				MTL::ComputeCommandEncoder *enc = static_cast<MTL::ComputeCommandEncoder *>(encoder);
				enc->setBuffers(p_buffers, p_offsets, p_range);
			} break;
		}
	}
}

void DirectEncoder::set(MTL::Buffer *p_buffer, NS::UInteger p_offset, uint32_t p_index) {
	if (cache.update(p_buffer, p_offset, p_index)) {
		switch (mode) {
			case RENDER: {
				MTL::RenderCommandEncoder *enc = static_cast<MTL::RenderCommandEncoder *>(encoder);
				enc->setVertexBuffer(p_buffer, p_offset, p_index);
				enc->setFragmentBuffer(p_buffer, p_offset, p_index);
			} break;
			case COMPUTE: {
				MTL::ComputeCommandEncoder *enc = static_cast<MTL::ComputeCommandEncoder *>(encoder);
				enc->setBuffer(p_buffer, p_offset, p_index);
			} break;
		}
	}
}

void DirectEncoder::set(MTL::SamplerState **p_samplers, NS::Range p_range) {
	if (cache.update(p_range, p_samplers)) {
		switch (mode) {
			case RENDER: {
				MTL::RenderCommandEncoder *enc = static_cast<MTL::RenderCommandEncoder *>(encoder);
				enc->setVertexSamplerStates(p_samplers, p_range);
				enc->setFragmentSamplerStates(p_samplers, p_range);
			} break;
			case COMPUTE: {
				MTL::ComputeCommandEncoder *enc = static_cast<MTL::ComputeCommandEncoder *>(encoder);
				enc->setSamplerStates(p_samplers, p_range);
			} break;
		}
	}
}

void DirectEncoder::set(MTL::AccelerationStructure *p_acceleration_structure, uint32_t p_index) {
	DEV_ASSERT(mode == COMPUTE);
	if (cache.update(p_acceleration_structure, p_index)) {
		MTL::ComputeCommandEncoder *enc = static_cast<MTL::ComputeCommandEncoder *>(encoder);
		enc->setAccelerationStructure(p_acceleration_structure, p_index);
	}
}

GODOT_CLANG_WARNING_PUSH_AND_IGNORE("-Wunguarded-availability-new")

void MDCommandBuffer::_set_arg_buffer(MTL::RenderCommandEncoder *p_enc, const UniformSet &p_shader_set, MTL::Buffer *p_buffer, uint32_t p_offset, uint32_t p_set_index) {
	if (p_shader_set.active_stages.has_flag(RDD::SHADER_STAGE_VERTEX_BIT) &&
			render.arg_buffer_cache[RenderState::ARG_BUFFER_STAGE_VERTEX].update(p_buffer, p_offset, p_set_index)) {
		p_enc->setVertexBuffer(p_buffer, p_offset, p_set_index);
	}
	if (p_shader_set.active_stages.has_flag(RDD::SHADER_STAGE_FRAGMENT_BIT) &&
			render.arg_buffer_cache[RenderState::ARG_BUFFER_STAGE_FRAGMENT].update(p_buffer, p_offset, p_set_index)) {
		p_enc->setFragmentBuffer(p_buffer, p_offset, p_set_index);
	}
}

void MDCommandBuffer::_bind_uniforms_argument_buffers(MDUniformSet *p_set, MDShader *p_shader, uint32_t p_set_index, uint32_t p_dynamic_offsets) {
	DEV_ASSERT(p_shader->uses_argument_buffers);
	DEV_ASSERT(render.encoder.get() != nullptr);

	MTL::RenderCommandEncoder *enc = render.encoder.get();
	render.resource_tracker.merge_from(p_set->usage_to_resources);

	const UniformSet &shader_set = p_shader->sets[p_set_index];

	// Check if this set has dynamic uniforms.
	if (!shader_set.dynamic_uniforms.is_empty()) {
		// Allocate from the ring buffer.
		uint32_t buffer_size = p_set->arg_buffer_data.size();
		MDRingBuffer::Allocation alloc = allocate_arg_buffer(buffer_size);

		// Copy the base argument buffer data.
		memcpy(alloc.ptr, p_set->arg_buffer_data.ptr(), buffer_size);

		// Update dynamic buffer GPU addresses.
		uint64_t *ptr = (uint64_t *)alloc.ptr;
		DynamicOffsetLayout layout = p_shader->dynamic_offset_layout;
		uint32_t dynamic_index = 0;

		for (uint32_t i : shader_set.dynamic_uniforms) {
			const RDD::BoundUniform &uniform = p_set->uniforms[i];
			const UniformInfo &ui = shader_set.uniforms[i];
			const UniformInfo::Indexes &idx = ui.arg_buffer;

			uint32_t shift = layout.get_offset_index_shift(p_set_index, dynamic_index);
			dynamic_index++;
			uint32_t frame_idx = (p_dynamic_offsets >> shift) & 0xf;

			const MetalBufferDynamicInfo *buf_info = (const MetalBufferDynamicInfo *)uniform.ids[0].id;
			uint64_t gpu_address = buf_info->buffer.get()->gpuAddress() + frame_idx * buf_info->size_bytes;
			*(uint64_t *)(ptr + idx.buffer) = gpu_address;
		}

		_set_arg_buffer(enc, shader_set, alloc.buffer, alloc.offset, p_set_index);
	} else {
		_set_arg_buffer(enc, shader_set, p_set->arg_buffer.buffer.get(), 0, p_set_index);
	}
}

void MDCommandBuffer::_bind_uniforms_direct(MDUniformSet *p_set, MDShader *p_shader, DirectEncoder p_enc, uint32_t p_set_index, uint32_t p_dynamic_offsets) {
	DEV_ASSERT(!p_shader->uses_argument_buffers);

	const UniformSet &set = p_shader->sets[p_set_index];
	DynamicOffsetLayout layout = p_shader->dynamic_offset_layout;
	uint32_t dynamic_index = 0;

	for (uint32_t i = 0; i < MIN(p_set->uniforms.size(), set.uniforms.size()); i++) {
		const RDD::BoundUniform &uniform = p_set->uniforms[i];
		const UniformInfo &ui = set.uniforms[i];
		const UniformInfo::Indexes &indexes = ui.slot;

		uint32_t frame_idx;
		if (uniform.is_dynamic()) {
			uint32_t shift = layout.get_offset_index_shift(p_set_index, dynamic_index);
			dynamic_index++;
			frame_idx = (p_dynamic_offsets >> shift) & 0xf;
		} else {
			frame_idx = 0;
		}

		switch (uniform.type) {
			case RDD::UNIFORM_TYPE_SAMPLER: {
				size_t count = uniform.ids.size();
				MTL::SamplerState **objects = ALLOCA_ARRAY(MTL::SamplerState *, count);
				for (size_t j = 0; j < count; j += 1) {
					objects[j] = rid::get<MTL::SamplerState>(uniform.ids[j]);
				}
				NS::Range sampler_range = { indexes.sampler, count };
				p_enc.set(objects, sampler_range);
			} break;
			case RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
				size_t count = uniform.ids.size() / 2;
				MTL::Texture **textures = ALLOCA_ARRAY(MTL::Texture *, count);
				MTL::SamplerState **samplers = ALLOCA_ARRAY(MTL::SamplerState *, count);
				for (uint32_t j = 0; j < count; j += 1) {
					samplers[j] = rid::get<MTL::SamplerState>(uniform.ids[j * 2 + 0]);
					textures[j] = rid::get<RDM::TextureInfo>(uniform.ids[j * 2 + 1])->texture.get();
				}
				NS::Range sampler_range = { indexes.sampler, count };
				NS::Range texture_range = { indexes.texture, count };
				p_enc.set(samplers, sampler_range);
				p_enc.set(textures, texture_range);
			} break;
			case RDD::UNIFORM_TYPE_TEXTURE: {
				size_t count = uniform.ids.size();
				MTL::Texture **objects = ALLOCA_ARRAY(MTL::Texture *, count);
				for (size_t j = 0; j < count; j += 1) {
					objects[j] = rid::get<RDM::TextureInfo>(uniform.ids[j])->texture.get();
				}
				NS::Range texture_range = { indexes.texture, count };
				p_enc.set(objects, texture_range);
			} break;
			case RDD::UNIFORM_TYPE_IMAGE: {
				size_t count = uniform.ids.size();
				MTL::Texture **objects = ALLOCA_ARRAY(MTL::Texture *, count);
				for (size_t j = 0; j < count; j += 1) {
					objects[j] = rid::get<RDM::TextureInfo>(uniform.ids[j])->texture.get();
				}
				NS::Range texture_range = { indexes.texture, count };
				p_enc.set(objects, texture_range);

				if (indexes.buffer != UINT32_MAX) {
					// Emulated atomic image access.
					MTL::Buffer **bufs = ALLOCA_ARRAY(MTL::Buffer *, count);
					for (size_t j = 0; j < count; j += 1) {
						MTL::Texture *obj = objects[j];
						MTL::Texture *tex = obj->parentTexture() ? obj->parentTexture() : obj;
						bufs[j] = tex->buffer();
					}
					NS::UInteger *offs = ALLOCA_ARRAY(NS::UInteger, count);
					bzero(offs, sizeof(NS::UInteger) * count);
					NS::Range buffer_range = { indexes.buffer, count };
					p_enc.set(bufs, offs, buffer_range);
				}
			} break;
			case RDD::UNIFORM_TYPE_TEXTURE_BUFFER: {
				ERR_PRINT("not implemented: UNIFORM_TYPE_TEXTURE_BUFFER");
			} break;
			case RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
				ERR_PRINT("not implemented: UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER");
			} break;
			case RDD::UNIFORM_TYPE_IMAGE_BUFFER: {
				CRASH_NOW_MSG("not implemented: UNIFORM_TYPE_IMAGE_BUFFER");
			} break;
			case RDD::UNIFORM_TYPE_UNIFORM_BUFFER:
			case RDD::UNIFORM_TYPE_STORAGE_BUFFER: {
				const RDM::BufferInfo *buf_info = (const RDM::BufferInfo *)uniform.ids[0].id;
				p_enc.set(buf_info->buffer.get(), 0, indexes.buffer);
			} break;
			case RDD::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC:
			case RDD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
				const MetalBufferDynamicInfo *buf_info = (const MetalBufferDynamicInfo *)uniform.ids[0].id;
				p_enc.set(buf_info->buffer.get(), frame_idx * buf_info->size_bytes, indexes.buffer);
			} break;
			case RDD::UNIFORM_TYPE_INPUT_ATTACHMENT: {
				size_t count = uniform.ids.size();
				MTL::Texture **objects = ALLOCA_ARRAY(MTL::Texture *, count);
				for (size_t j = 0; j < count; j += 1) {
					objects[j] = rid::get<RDM::TextureInfo>(uniform.ids[j])->texture.get();
				}
				NS::Range texture_range = { indexes.texture, count };
				p_enc.set(objects, texture_range);
			} break;
			case RDD::UNIFORM_TYPE_ACCELERATION_STRUCTURE: {
				const MDAccelerationStructure *acceleration_structure = (const MDAccelerationStructure *)uniform.ids[0].id;
				DEV_ASSERT(acceleration_structure != nullptr && acceleration_structure->accel);
				p_enc.set(acceleration_structure->accel.get(), indexes.buffer);
				// The direct bind makes only the TLAS itself resident; Metal
				// requires the primitive structures it references to be marked
				// explicitly before they can be intersected.
				if (p_enc.mode == DirectEncoder::COMPUTE) {
					MTL::ComputeCommandEncoder *enc = static_cast<MTL::ComputeCommandEncoder *>(p_enc.encoder);
					if (!acceleration_structure->resident_blases.is_empty()) {
						enc->useResources(reinterpret_cast<const MTL::Resource *const *>(acceleration_structure->resident_blases.ptr()), acceleration_structure->resident_blases.size(), MTL::ResourceUsageRead);
					}
					// Tracing dereferences raw device addresses (geometry,
					// material data); those buffers need residency too.
					device_driver->encode_bda_residency(enc);
				}
			} break;
			default: {
				DEV_ASSERT(false);
			}
		}
	}
}

// Start wiring the next ray table while the GPU builds acceleration structures.
// Normal encoder declarations still handle residency and hazards.
struct MDTexturePrefetch {
	NS::SharedPtr<MTL::ResidencySet> resident;
	LocalVector<NS::SharedPtr<MTL::Texture>> textures;
	uint64_t bytes = 0;
	uint64_t queued = 0;
	uint64_t started = 0;
	uint64_t returned = 0;
	uint64_t completed = 0;

	~MDTexturePrefetch() {
		if (resident) {
			if (__builtin_available(macOS 15.0, iOS 18.0, tvOS 18.0, visionOS 2.0, *)) {
				resident->endResidency();
			}
		}
		// Only the last owner reads both the worker and completion timestamps.
		if (queued) {
			fprintf(stderr, "METAL_RT_PREFETCH count=%u bytes=%llu queue_ns=%llu request_ns=%llu-%llu complete_ns=%llu end_ns=%llu\n",
					textures.size(), bytes, queued, started, returned, completed, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
		}
	}

	void request() {
		if (__builtin_available(macOS 15.0, iOS 18.0, tvOS 18.0, visionOS 2.0, *)) {
			auto desc = NS::TransferPtr(MTL::ResidencySetDescriptor::alloc()->init());
			desc->setInitialCapacity(textures.size());
			desc->setLabel(MTLSTR("Ray texture prefetch"));
			NS::Error *error = nullptr;
			resident = NS::TransferPtr(textures[0]->device()->newResidencySet(desc.get(), &error));
			if (!resident) {
				return;
			}
			for (const auto &texture : textures) {
				resident->addAllocation(texture.get());
			}
			resident->commit();
			started = queued ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
			resident->requestResidency();
			returned = queued ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
		}
	}
};

static void _prefetch_ray_textures(const MDUniformSet *p_set, const UniformSet &p_layout, MTL::CommandBuffer *p_commands) {
	// Claim each view on first use, even when a table is too small. An update
	// to one material should not cause us to pin the entire table again.
	HashSet<MTL::Texture *> roots;
	uint64_t bytes = 0;
	for (uint32_t i = 0; i < MIN(p_set->uniforms.size(), p_layout.uniforms.size()); i++) {
		const RDD::BoundUniform &uniform = p_set->uniforms[i];
		if (uniform.type != RDD::UNIFORM_TYPE_TEXTURE || p_layout.uniforms[i].arrayLength != RenderingShaderContainerMetal::UniformData::UNBOUNDED_ARRAY_LENGTH) {
			continue;
		}
		for (const auto &id : uniform.ids) {
			RDM::TextureInfo *info = rid::get<RDM::TextureInfo>(id);
			if (info->imported || info->rasterization_rate_map || !info->ray_texture_seen.set_if_clear()) {
				continue;
			}
			MTL::Texture *root = info->texture.get();
			while (root->parentTexture()) {
				root = root->parentTexture();
			}
			if (root->storageMode() != MTL::StorageModePrivate || root->heap() || root->buffer() || (root->usage() & MTL::TextureUsageShaderWrite) || roots.has(root)) {
				continue;
			}
			roots.insert(root);
			bytes += root->allocatedSize();
		}
	}
	// Small updates have little work to overlap with the residency request.
	constexpr uint64_t MIN_PREFETCH_BYTES = 512ULL * 1024 * 1024;
	if (bytes < MIN_PREFETCH_BYTES) {
		return;
	}

	auto batch = std::make_shared<MDTexturePrefetch>();
	batch->textures.reserve(roots.size());
	for (MTL::Texture *root : roots) {
		batch->textures.push_back(NS::RetainPtr(root));
	}
	static const bool profile = OS::get_singleton()->get_environment("GODOT_MTL_RT_TEXTURE_TIMES") == "1";
	if (profile) {
		batch->bytes = bytes;
		batch->queued = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	}

	// A command buffer with unretained references can complete while the
	// worker is still in Metal. Both must release their reference before
	// ending residency. A late worker skips a batch that has already retired.
	p_commands->addCompletedHandler([batch](MTL::CommandBuffer *) {
		if (batch->queued) {
			batch->completed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		}
	});
	std::weak_ptr<MDTexturePrefetch> weak = batch;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		if (auto pending = weak.lock()) {
			NS::AutoreleasePool *pool = NS::AutoreleasePool::alloc()->init();
			pending->request();
			pool->release();
		}
	});
}

void MDCommandBuffer::_bind_uniforms_argument_buffers_compute(MDUniformSet *p_set, MDShader *p_shader, uint32_t p_set_index, uint32_t p_dynamic_offsets) {
	DEV_ASSERT(p_shader->uses_argument_buffers);
	DEV_ASSERT(compute.encoder);

	MTL::ComputeCommandEncoder *enc = compute.encoder.get();
	compute.resource_tracker.merge_from(p_set->usage_to_resources);

	// Acceleration structures are standalone allocations, not suballocations
	// of the heaps declared by _encode_residency(). The referenced BLASes
	// may also change between builds of the same TLAS.
	bool uses_addresses = false;
	for (const RDD::BoundUniform &uniform : p_set->uniforms) {
		if (uniform.type != RDD::UNIFORM_TYPE_ACCELERATION_STRUCTURE) {
			continue;
		}
		const MDAccelerationStructure *acceleration_structure = (const MDAccelerationStructure *)uniform.ids[0].id;
		DEV_ASSERT(acceleration_structure != nullptr && acceleration_structure->accel);
		if (sync_mode != RDM::SyncMode::HazardTracking) {
			enc->useResource(acceleration_structure->accel.get(), MTL::ResourceUsageRead);
		}
		if (!acceleration_structure->resident_blases.is_empty()) {
			enc->useResources(reinterpret_cast<const MTL::Resource *const *>(acceleration_structure->resident_blases.ptr()), acceleration_structure->resident_blases.size(), MTL::ResourceUsageRead);
		}
		uses_addresses = true;
	}
	if (uses_addresses) {
		// Full and cutout TLAS share the same address registry. On devices
		// without residency sets, avoid submitting that entire list twice.
		device_driver->encode_bda_residency(enc);
	}

	const UniformSet &shader_set = p_shader->sets[p_set_index];
	if (!shader_set.active_stages.has_flag(RDD::SHADER_STAGE_COMPUTE_BIT)) {
		return;
	}

	if (p_set->ray_texture_prefetch_pending.is_set() && compute.pipeline->type == MDPipelineType::Raytracing && p_set->ray_texture_prefetch_pending.clear_if_set()) {
		_prefetch_ray_textures(p_set, shader_set, command_buffer());
	}

	// Check if this set has dynamic uniforms.
	if (!shader_set.dynamic_uniforms.is_empty()) {
		// Allocate from the ring buffer.
		uint32_t buffer_size = p_set->arg_buffer_data.size();
		MDRingBuffer::Allocation alloc = allocate_arg_buffer(buffer_size);

		// Copy the base argument buffer data.
		memcpy(alloc.ptr, p_set->arg_buffer_data.ptr(), buffer_size);

		// Update dynamic buffer GPU addresses.
		uint64_t *ptr = (uint64_t *)alloc.ptr;
		DynamicOffsetLayout layout = p_shader->dynamic_offset_layout;
		uint32_t dynamic_index = 0;

		for (uint32_t i : shader_set.dynamic_uniforms) {
			const RDD::BoundUniform &uniform = p_set->uniforms[i];
			const UniformInfo &ui = shader_set.uniforms[i];
			const UniformInfo::Indexes &idx = ui.arg_buffer;

			uint32_t shift = layout.get_offset_index_shift(p_set_index, dynamic_index);
			dynamic_index++;
			uint32_t frame_idx = (p_dynamic_offsets >> shift) & 0xf;

			const MetalBufferDynamicInfo *buf_info = (const MetalBufferDynamicInfo *)uniform.ids[0].id;
			uint64_t gpu_address = buf_info->buffer.get()->gpuAddress() + frame_idx * buf_info->size_bytes;
			*(uint64_t *)(ptr + idx.buffer) = gpu_address;
		}

		enc->setBuffer(alloc.buffer, alloc.offset, p_set_index);
	} else {
		enc->setBuffer(p_set->arg_buffer.buffer.get(), 0, p_set_index);
	}
}

GODOT_CLANG_WARNING_POP
