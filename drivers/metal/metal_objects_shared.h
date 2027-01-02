/**************************************************************************/
/*  metal_objects_shared.h                                                */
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

#pragma once

#include "core/templates/safe_refcount.h"
#include "drivers/metal/metal_allocator.h"
#include "drivers/metal/metal_device_properties.h"
#include "drivers/metal/metal_utils.h"
#include "drivers/metal/pixel_formats.h"
#include "drivers/metal/rendering_shader_container_metal.h"
#include "drivers/metal/sha256_digest.h"

#ifdef DEBUG_ENABLED
#include "core/os/os.h"
#endif

#include <CoreFoundation/CoreFoundation.h>

#include <atomic>
#include <memory>
#include <optional>

class RenderingDeviceDriverMetal;
class MDAccelerationStructure;
struct MDAccelerationStructureInstance;

using RDC = RenderingDeviceCommons;

enum ShaderStageUsage : uint32_t {
	None = 0,
	Vertex = RDD::SHADER_STAGE_VERTEX_BIT,
	Fragment = RDD::SHADER_STAGE_FRAGMENT_BIT,
	TesselationControl = RDD::SHADER_STAGE_TESSELATION_CONTROL_BIT,
	TesselationEvaluation = RDD::SHADER_STAGE_TESSELATION_EVALUATION_BIT,
	Compute = RDD::SHADER_STAGE_COMPUTE_BIT,
};

_FORCE_INLINE_ ShaderStageUsage &operator|=(ShaderStageUsage &p_a, int p_b) {
	p_a = ShaderStageUsage(uint32_t(p_a) | uint32_t(p_b));
	return p_a;
}

struct ClearAttKey {
	const static uint32_t COLOR_COUNT = MAX_COLOR_ATTACHMENT_COUNT;
	const static uint32_t DEPTH_INDEX = COLOR_COUNT;
	const static uint32_t STENCIL_INDEX = DEPTH_INDEX + 1;
	const static uint32_t ATTACHMENT_COUNT = STENCIL_INDEX + 1;

	enum Flags : uint16_t {
		CLEAR_FLAGS_NONE = 0,
		CLEAR_FLAGS_LAYERED = 1 << 0,
	};

	Flags flags = CLEAR_FLAGS_NONE;
	uint16_t sample_count = 0;
	uint16_t pixel_formats[ATTACHMENT_COUNT] = { 0 };

	_FORCE_INLINE_ void set_color_format(uint32_t p_idx, MTL::PixelFormat p_fmt) { pixel_formats[p_idx] = p_fmt; }
	_FORCE_INLINE_ void set_depth_format(MTL::PixelFormat p_fmt) { pixel_formats[DEPTH_INDEX] = p_fmt; }
	_FORCE_INLINE_ void set_stencil_format(MTL::PixelFormat p_fmt) { pixel_formats[STENCIL_INDEX] = p_fmt; }
	_FORCE_INLINE_ MTL::PixelFormat depth_format() const { return (MTL::PixelFormat)pixel_formats[DEPTH_INDEX]; }
	_FORCE_INLINE_ MTL::PixelFormat stencil_format() const { return (MTL::PixelFormat)pixel_formats[STENCIL_INDEX]; }
	_FORCE_INLINE_ void enable_layered_rendering() { flags::set(flags, CLEAR_FLAGS_LAYERED); }

	_FORCE_INLINE_ bool is_enabled(uint32_t p_idx) const { return pixel_formats[p_idx] != 0; }

	_FORCE_INLINE_ bool has_color_attachment() const {
		for (uint32_t i = 0; i < COLOR_COUNT; i++) {
			if (is_enabled(i)) {
				return true;
			}
		}
		return false;
	}
	_FORCE_INLINE_ bool is_depth_enabled() const { return pixel_formats[DEPTH_INDEX] != 0; }
	_FORCE_INLINE_ bool is_stencil_enabled() const { return pixel_formats[STENCIL_INDEX] != 0; }
	_FORCE_INLINE_ bool is_layered_rendering_enabled() const { return flags::any(flags, CLEAR_FLAGS_LAYERED); }

	_FORCE_INLINE_ bool operator==(const ClearAttKey &p_rhs) const {
		return memcmp(this, &p_rhs, sizeof(ClearAttKey)) == 0;
	}

	uint32_t hash() const {
		uint32_t h = hash_murmur3_one_32(flags);
		h = hash_murmur3_one_32(sample_count, h);
		h = hash_murmur3_buffer(pixel_formats, ATTACHMENT_COUNT * sizeof(pixel_formats[0]), h);
		return hash_fmix32(h);
	}
};

#pragma mark - Cached Buffer

struct API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDCachedBuffer {
	MTL::Buffer *buffer = nullptr;
	void *contents = nullptr;
	uint64_t gpu_address = 0;
	NS::UInteger length = 0;

	MDCachedBuffer() = default;

	explicit MDCachedBuffer(MTL::Buffer *p_buffer) :
			buffer(p_buffer),
			contents(p_buffer->contents()),
			length(p_buffer->length()) {
		if (__builtin_available(macOS 13.0, iOS 16.0, tvOS 16.0, *)) {
			gpu_address = p_buffer->gpuAddress();
		}
	}
};

#pragma mark - Ring Buffer

/// A ring buffer backed by MTLBuffer instances for transient GPU allocations.
/// Allocations are 16-byte aligned with a minimum size of 16 bytes.
/// When the current buffer is exhausted, a new buffer is allocated.
class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDRingBuffer {
public:
	static constexpr uint32_t DEFAULT_BUFFER_SIZE = 512 * 1024;
	static constexpr uint32_t MIN_BLOCK_SIZE = 16;
	static constexpr uint32_t ALIGNMENT = 16;

	struct Allocation {
		void *ptr = nullptr;
		MTL::Buffer *buffer = nullptr;
		uint64_t gpu_address = 0;
		uint32_t offset = 0;

		_FORCE_INLINE_ bool is_valid() const { return ptr != nullptr; }
	};

private:
	MetalAllocator *allocator = nullptr;
	LocalVector<MetalBuffer> segments;
	LocalVector<MDCachedBuffer> cached_buffers;
	LocalVector<uint32_t> heads;
	uint32_t current_segment = 0;
	uint32_t buffer_size = DEFAULT_BUFFER_SIZE;

	_FORCE_INLINE_ uint32_t alloc_segment() {
		MetalBuffer segment = allocator->new_buffer(buffer_size, MTL::ResourceStorageModeShared | MTL::ResourceHazardTrackingModeUntracked);
		MTL::Buffer *buffer = segment.buffer.get();
		segments.push_back(segment);
		cached_buffers.push_back(MDCachedBuffer(buffer));
		heads.push_back(0);

		return cached_buffers.size() - 1;
	}

public:
	MDRingBuffer() = default;

	MDRingBuffer(MetalAllocator *p_allocator, uint32_t p_buffer_size = DEFAULT_BUFFER_SIZE) :
			allocator(p_allocator), buffer_size(p_buffer_size) {}

	~MDRingBuffer() {
		for (MetalBuffer &segment : segments) {
			allocator->free_buffer(segment);
		}
	}

	/// Allocates a block of memory from the ring buffer.
	/// Returns an Allocation with the pointer, buffer, and offset.
	_FORCE_INLINE_ Allocation allocate(uint32_t p_size) {
		p_size = MAX(p_size, MIN_BLOCK_SIZE);
		p_size = (p_size + ALIGNMENT - 1) & ~(ALIGNMENT - 1);

		if (cached_buffers.is_empty()) {
			alloc_segment();
		}

		uint32_t aligned_head = (heads[current_segment] + ALIGNMENT - 1) & ~(ALIGNMENT - 1);

		if (aligned_head + p_size > buffer_size) {
			// Current segment exhausted, try to find one with space or allocate new.
			bool found = false;
			for (uint32_t i = 0; i < cached_buffers.size(); i++) {
				uint32_t ah = (heads[i] + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
				if (ah + p_size <= buffer_size) {
					current_segment = i;
					aligned_head = ah;
					found = true;
					break;
				}
			}

			if (!found) {
				current_segment = alloc_segment();
				aligned_head = 0;
			}
		}

		MDCachedBuffer &cb = cached_buffers[current_segment];
		Allocation alloc;
		alloc.buffer = cb.buffer;
		alloc.offset = aligned_head;
		alloc.ptr = static_cast<uint8_t *>(cb.contents) + aligned_head;
		alloc.gpu_address = cb.gpu_address + aligned_head;
		heads[current_segment] = aligned_head + p_size;

		return alloc;
	}

	/// Resets all segments for reuse. Call at frame boundaries when GPU work is complete.
	_FORCE_INLINE_ void reset() {
		for (uint32_t &head : heads) {
			head = 0;
		}
		current_segment = 0;
	}
};

#pragma mark - Resource Factory

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDResourceFactory {
private:
	MTL::Device *device;
	PixelFormats &pixel_formats;
	uint32_t max_buffer_count;

	NS::SharedPtr<MTL::Function> new_func(NS::String *p_source, NS::String *p_name, NS::Error **p_error);
	NS::SharedPtr<MTL::Function> new_clear_vert_func(ClearAttKey &p_key);
	NS::SharedPtr<MTL::Function> new_clear_frag_func(ClearAttKey &p_key);
	const char *get_format_type_string(MTL::PixelFormat p_fmt) const;

	_FORCE_INLINE_ uint32_t get_vertex_buffer_index(uint32_t p_binding) {
		return (max_buffer_count - 1) - p_binding;
	}

public:
	NS::SharedPtr<MTL::RenderPipelineState> new_clear_pipeline_state(ClearAttKey &p_key, NS::Error **p_error);
	NS::SharedPtr<MTL::RenderPipelineState> new_empty_draw_pipeline_state(ClearAttKey &p_key, NS::Error **p_error);
	NS::SharedPtr<MTL::DepthStencilState> new_depth_stencil_state(bool p_use_depth, bool p_use_stencil);

	MDResourceFactory(MTL::Device *p_device, PixelFormats &p_pixel_formats, uint32_t p_max_buffer_count) :
			device(p_device), pixel_formats(p_pixel_formats), max_buffer_count(p_max_buffer_count) {}
	~MDResourceFactory() = default;
};

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDResourceCache {
private:
	typedef HashMap<ClearAttKey, NS::SharedPtr<MTL::RenderPipelineState>> HashMap;
	std::unique_ptr<MDResourceFactory> resource_factory;
	HashMap clear_states;
	HashMap empty_draw_states;

	struct {
		NS::SharedPtr<MTL::DepthStencilState> all;
		NS::SharedPtr<MTL::DepthStencilState> depth_only;
		NS::SharedPtr<MTL::DepthStencilState> stencil_only;
		NS::SharedPtr<MTL::DepthStencilState> none;
	} clear_depth_stencil_state;

public:
	MTL::RenderPipelineState *get_clear_render_pipeline_state(ClearAttKey &p_key, NS::Error **p_error);
	MTL::RenderPipelineState *get_empty_draw_pipeline_state(ClearAttKey &p_key, NS::Error **p_error);
	MTL::DepthStencilState *get_depth_stencil_state(bool p_use_depth, bool p_use_stencil);

	explicit MDResourceCache(MTL::Device *p_device, PixelFormats &p_pixel_formats, uint32_t p_max_buffer_count) :
			resource_factory(new MDResourceFactory(p_device, p_pixel_formats, p_max_buffer_count)) {}
	~MDResourceCache() = default;
};

/**
 * Returns an index that can be used to map a shader stage to an index in a fixed-size array that is used for
 * a single pipeline type.
 */
_FORCE_INLINE_ static uint32_t to_index(RDD::ShaderStage p_s) {
	switch (p_s) {
		case RenderingDeviceCommons::SHADER_STAGE_VERTEX:
		case RenderingDeviceCommons::SHADER_STAGE_TESSELATION_CONTROL:
		case RenderingDeviceCommons::SHADER_STAGE_TESSELATION_EVALUATION:
		case RenderingDeviceCommons::SHADER_STAGE_COMPUTE:
		default:
			return 0;
		case RenderingDeviceCommons::SHADER_STAGE_FRAGMENT:
			return 1;
	}
}

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDFrameBuffer {
public:
	Size2i size;
	MTL::RasterizationRateMap *rasterization_rate_map = nullptr;

	virtual MTL::Texture *get_texture(uint32_t p_idx) const = 0;
	virtual bool has_texture(uint32_t p_idx) const = 0;

	virtual ~MDFrameBuffer() = default;
};

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDFrameBufferTexture : public MDFrameBuffer {
	Vector<MTL::Texture *> textures;

public:
	MDFrameBufferTexture(Vector<MTL::Texture *> p_textures, Size2i p_size) {
		textures = p_textures;
		size = p_size;
	}
	MDFrameBufferTexture() {}

	MTL::Texture *get_texture(uint32_t p_idx) const override {
		return textures[p_idx];
	}

	bool has_texture(uint32_t p_idx) const override {
		return textures[p_idx] != nullptr;
	}

	void set_texture(uint32_t p_idx, MTL::Texture *p_texture) {
		textures.write[p_idx] = p_texture;
	}

	void unset_texture(uint32_t p_idx) {
		textures.write[p_idx] = nullptr;
	}

	void set_texture_count(uint32_t p_size) {
		textures.resize(p_size);
	}
};

template <>
struct HashMapComparatorDefault<RDD::ShaderID> {
	static bool compare(const RDD::ShaderID &p_lhs, const RDD::ShaderID &p_rhs) {
		return p_lhs.id == p_rhs.id;
	}
};

template <>
struct HashMapComparatorDefault<RDD::BufferID> {
	static bool compare(const RDD::BufferID &p_lhs, const RDD::BufferID &p_rhs) {
		return p_lhs.id == p_rhs.id;
	}
};

template <>
struct HashMapComparatorDefault<RDD::TextureID> {
	static bool compare(const RDD::TextureID &p_lhs, const RDD::TextureID &p_rhs) {
		return p_lhs.id == p_rhs.id;
	}
};

template <>
struct HashMapHasherDefaultImpl<RDD::BufferID> {
	static _FORCE_INLINE_ uint32_t hash(const RDD::BufferID &p_value) {
		return HashMapHasherDefaultImpl<uint64_t>::hash(p_value.id);
	}
};

template <>
struct HashMapHasherDefaultImpl<RDD::TextureID> {
	static _FORCE_INLINE_ uint32_t hash(const RDD::TextureID &p_value) {
		return HashMapHasherDefaultImpl<uint64_t>::hash(p_value.id);
	}
};

namespace rid {

template <typename T>
_FORCE_INLINE_ T *get(RDD::ID p_id) {
	return reinterpret_cast<T *>(p_id.id);
}

template <typename T>
_FORCE_INLINE_ T *get(uint64_t p_id) {
	return reinterpret_cast<T *>(p_id);
}

} // namespace rid

#pragma mark - Render Pass Types

class MDRenderPass;

enum class MDAttachmentType : uint8_t {
	None = 0,
	Color = 1 << 0,
	Depth = 1 << 1,
	Stencil = 1 << 2,
};

_FORCE_INLINE_ MDAttachmentType &operator|=(MDAttachmentType &p_a, MDAttachmentType p_b) {
	flags::set(p_a, p_b);
	return p_a;
}

_FORCE_INLINE_ bool operator&(MDAttachmentType p_a, MDAttachmentType p_b) {
	return uint8_t(p_a) & uint8_t(p_b);
}

struct MDSubpass {
	uint32_t subpass_index = 0;
	uint32_t view_count = 0;
	LocalVector<RDD::AttachmentReference> input_references;
	LocalVector<RDD::AttachmentReference> color_references;
	RDD::AttachmentReference depth_stencil_reference;
	LocalVector<RDD::AttachmentReference> resolve_references;
	RDD::AttachmentReference depth_resolve_reference;

	MTLFmtCaps getRequiredFmtCapsForAttachmentAt(uint32_t p_index) const;
};

struct API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDAttachment {
private:
	uint32_t index = 0;
	uint32_t firstUseSubpassIndex = 0;
	uint32_t lastUseSubpassIndex = 0;

public:
	MTL::PixelFormat format = MTL::PixelFormatInvalid;
	MDAttachmentType type = MDAttachmentType::None;
	MTL::LoadAction loadAction = MTL::LoadActionDontCare;
	MTL::StoreAction storeAction = MTL::StoreActionDontCare;
	MTL::LoadAction stencilLoadAction = MTL::LoadActionDontCare;
	MTL::StoreAction stencilStoreAction = MTL::StoreActionDontCare;
	uint32_t samples = 1;

	/*!
	 * @brief Returns true if this attachment is first used in the given subpass.
	 * @param p_subpass
	 * @return
	 */
	_FORCE_INLINE_ bool isFirstUseOf(const MDSubpass &p_subpass) const {
		return p_subpass.subpass_index == firstUseSubpassIndex;
	}

	/*!
	 * @brief Returns true if this attachment is last used in the given subpass.
	 * @param p_subpass
	 * @return
	 */
	_FORCE_INLINE_ bool isLastUseOf(const MDSubpass &p_subpass) const {
		return p_subpass.subpass_index == lastUseSubpassIndex;
	}

	void linkToSubpass(const MDRenderPass &p_pass);

	MTL::StoreAction getMTLStoreAction(const MDSubpass &p_subpass,
			bool p_is_rendering_entire_area,
			bool p_has_resolve,
			bool p_can_resolve,
			bool p_is_stencil) const;
	bool configureDescriptor(MTL::RenderPassAttachmentDescriptor *p_desc,
			PixelFormats &p_pf,
			const MDSubpass &p_subpass,
			MTL::Texture *p_attachment,
			bool p_is_rendering_entire_area,
			bool p_has_resolve,
			bool p_can_resolve,
			bool p_is_stencil) const {
		p_desc->setTexture(p_attachment);

		MTL::LoadAction load;
		if (!p_is_rendering_entire_area || !isFirstUseOf(p_subpass)) {
			load = MTL::LoadActionLoad;
		} else {
			load = p_is_stencil ? (MTL::LoadAction)stencilLoadAction : (MTL::LoadAction)loadAction;
		}

		p_desc->setLoadAction(load);

		MTL::PixelFormat mtlFmt = p_attachment->pixelFormat();
		bool isDepthFormat = p_pf.isDepthFormat(mtlFmt);
		bool isStencilFormat = p_pf.isStencilFormat(mtlFmt);
		if (isStencilFormat && !p_is_stencil && !isDepthFormat) {
			p_desc->setStoreAction(MTL::StoreActionDontCare);
		} else {
			p_desc->setStoreAction(getMTLStoreAction(p_subpass, p_is_rendering_entire_area, p_has_resolve, p_can_resolve, p_is_stencil));
		}

		return load == MTL::LoadActionClear;
	}

	/** Returns whether this attachment should be cleared in the subpass. */
	bool shouldClear(const MDSubpass &p_subpass, bool p_is_stencil) const;
};

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDRenderPass {
public:
	LocalVector<MDAttachment> attachments;
	LocalVector<MDSubpass> subpasses;

	uint32_t get_sample_count() const {
		return attachments.is_empty() ? 1 : attachments[0].samples;
	}

	MDRenderPass(LocalVector<MDAttachment> &&p_attachments, LocalVector<MDSubpass> &&p_subpasses);
};

#pragma mark - Command Buffer Helpers

_FORCE_INLINE_ static MTL::Size MTLSizeFromVector3i(Vector3i p_size) {
	return MTL::Size{ (NS::UInteger)p_size.x, (NS::UInteger)p_size.y, (NS::UInteger)p_size.z };
}

_FORCE_INLINE_ static MTL::Origin MTLOriginFromVector3i(Vector3i p_origin) {
	return MTL::Origin{ (NS::UInteger)p_origin.x, (NS::UInteger)p_origin.y, (NS::UInteger)p_origin.z };
}

// Clamps the size so that the sum of the origin and size do not exceed the maximum size.
_FORCE_INLINE_ static MTL::Size clampMTLSize(MTL::Size p_size, MTL::Origin p_origin, MTL::Size p_max_size) {
	MTL::Size clamped;
	clamped.width = MIN(p_size.width, p_max_size.width - p_origin.x);
	clamped.height = MIN(p_size.height, p_max_size.height - p_origin.y);
	clamped.depth = MIN(p_size.depth, p_max_size.depth - p_origin.z);
	return clamped;
}

API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0))
_FORCE_INLINE_ static bool isArrayTexture(MTL::TextureType p_type) {
	return (p_type == MTL::TextureType3D ||
			p_type == MTL::TextureType2DArray ||
			p_type == MTL::TextureType2DMultisampleArray ||
			p_type == MTL::TextureType1DArray);
}

_FORCE_INLINE_ static bool operator==(MTL::Size p_a, MTL::Size p_b) {
	return p_a.width == p_b.width && p_a.height == p_b.height && p_a.depth == p_b.depth;
}

#pragma mark - Command Buffer Base

enum class MDCommandBufferStateType {
	None, // No encoder is currently active.
	Render, // A render pass encoder opened by the regular render-pass flow is active.
	InlineRender, // A one-off render encoder for clear/resolve helper commands is active.
	Compute, // A compute encoder is active.
	Blit, // A blit-style encoder is active.
	AccelerationStructure, // An encoder shared by consecutive BLAS refits is active.
};

/// Base struct for render state shared between MTL3 and MTL4 implementations.
struct RenderStateBase {
	LocalVector<MTL::Viewport> viewports;
	LocalVector<MTL::ScissorRect> scissors;
	std::optional<Color> blend_constants;

	// clang-format off
	enum DirtyFlag : uint16_t {
		DIRTY_NONE     = 0,
		DIRTY_PIPELINE = 1 << 0,
		DIRTY_UNIFORMS = 1 << 1,
		DIRTY_PUSH     = 1 << 2,
		DIRTY_VERTEX   = 1 << 3,
		DIRTY_VIEWPORT = 1 << 4,
		DIRTY_SCISSOR  = 1 << 5,
		DIRTY_RASTER   = 1 << 6,
		DIRTY_ALL      = (1 << 7) - 1,
	};
	// clang-format on
	BitField<DirtyFlag> dirty = DIRTY_NONE;
};

/// Alternating fences between render graph levels.
/// Every encoder in level k waits on fences[(k + 1) & 1] and updates fences[k & 1].
/// Command buffers recorded in order share one, so levels stay ordered across them.
class MDLevelFences {
	MTL::Fence *_fences[2] = { nullptr, nullptr };
	uint32_t _level = 0;
	// true when a fence was updated in the prior level and therefore must be
	// waited in the current level.
	bool _updated[2] = { false, false };
	bool _level_dirty = false;

public:
	void create(MTL::Device *p_device);
	~MDLevelFences();

	/// Returns the fence an encoder in the current level must wait on, or nullptr.
	/// Pass true for p_current_level when the encoder continues the one just closed.
	MTL::Fence *to_wait(bool p_current_level) const {
		uint32_t i = (p_current_level ? _level : _level + 1) & 1;
		return _updated[i] ? _fences[i] : nullptr;
	}

	/// Returns the fence an encoder in the current level must update.
	MTL::Fence *to_update() {
		uint32_t i = _level & 1;
		_updated[i] = true;
		_level_dirty = true;
		return _fences[i];
	}

	/// Closes the current level and opens the next one.
	void advance() {
		// Must stay a no-op on a clean level: external_pass() relies on the
		// next level still waiting F_prev when nothing here updated F_cur.
		if (_level_dirty) {
			_level_dirty = false;
			_level++;
		}
	}

	/// Returns the single fence an external pass must both wait on and update.
	/// No encoder may be open, as _level_dirty only reflects closed encoders.
	MTL::Fence *external_pass() {
		if (_level_dirty) {
			// An encoder in this level already waited F_prev and updated F_cur, so
			// waiting F_cur transitively covers the prior level, and updating F_cur
			// is what the next level waits on.
			return to_update();
		}
		// Nothing in this level has updated F_cur yet, so the pass joins the prior
		// level from the fence's point of view: it waits F_prev and updates F_prev.
		// Any later encoder in this level waits F_prev and so orders after the
		// pass; if the level stays clean, the next level is still this one and
		// waits F_prev too.
		uint32_t i = (_level + 1) & 1;
		_updated[i] = true;
		return _fences[i];
	}
};

/// Abstract base class for Metal command buffers, shared between MTL3 and MTL4 implementations.
class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDCommandBufferBase {
	LocalVector<CFTypeRef> _retained_resources;

protected:
	// From RenderingDevice
	static constexpr uint32_t MAX_PUSH_CONSTANT_SIZE = 128;

	MDCommandBufferStateType type = MDCommandBufferStateType::None;

	uint8_t push_constant_data[MAX_PUSH_CONSTANT_SIZE] = {};
	uint32_t push_constant_data_len = 0;
	MetalPushConstantBinding push_constant_binding;

	::RenderingDeviceDriverMetal *device_driver = nullptr;

	// Tracks where each begin_label() pushed its debug group, so that end_label()
	// can pop from the matching place. When an encoder is closed it pops every
	// label still on it (keeping the encoder balanced) and flags those entries
	// stale so the matching end_label() consumes the stack as a no-op.
	struct LabelStackEntry {
		MDCommandBufferStateType type;
		bool stale;
	};
	LocalVector<LabelStackEntry> label_stack;

	void release_resources();

#pragma mark - Level Fences

	// nullptr for hazard tracking, and for command buffers that record
	// concurrently, which are ordered by semaphores.
	MDLevelFences *_level_fences = nullptr;
	// true when the next encoder continues the encoder just closed and must
	// therefore wait F_cur rather than F_prev. Metal does not order encoders, so
	// subpasses split across encoders require an explicit dependency.
	bool _fence_wait_current_level = false;
#ifdef DEV_ENABLED
	// Set by _fence_to_wait(), consumed by _fence_to_update(): every encoder
	// that updates F_cur must have waited F_prev, or the level chain breaks.
	bool _fence_wait_issued = false;
#endif

	MTL::Fence *_fence_to_wait();
	MTL::Fence *_fence_to_update();

	/// Called when push constants are modified to mark the appropriate dirty flags.
	virtual void mark_push_constants_dirty() = 0;
	virtual void _begin() = 0;
	virtual void _commit() = 0;
	virtual void _end() = 0;

	/// Returns a reference to the render state base for viewport/scissor/blend operations.
	virtual RenderStateBase &get_render_state_base() = 0;

	/// Returns the view count for the current subpass.
	virtual uint32_t get_current_view_count() const = 0;

	/// Accessors for render pass state.
	virtual MDRenderPass *get_render_pass() const = 0;
	virtual MDFrameBuffer *get_frame_buffer() const = 0;
	virtual const MDSubpass &get_current_subpass() const = 0;
	virtual LocalVector<RDD::RenderPassClearValue> &get_clear_values() = 0;
	virtual const Rect2i &get_render_area() const = 0;
	virtual void end_render_encoding() = 0;

	void _populate_vertices(simd::float4 *p_vertices, Size2i p_fb_size, VectorView<Rect2i> p_rects);
	uint32_t _populate_vertices(simd::float4 *p_vertices, uint32_t p_index, const Rect2i &p_rect, Size2i p_fb_size);
	void _end_render_pass();
	void _render_clear_render_area();

public:
	virtual ~MDCommandBufferBase();

	void begin();
	void commit();
	void end();

	/// Closes the current level (command group) and opens the next one.
	void advance_sync_level();

	/// Returns the fence an externally encoded pass (MetalFX) must wait for and
	/// update, or nullptr under hazard tracking.
	MTL::Fence *external_pass_fence();

	/// The underlying Metal command buffer, for effects and queries that encode
	/// directly. Creates it if this is the first use in the frame.
	virtual MTL::CommandBuffer *get_command_buffer() = 0;

	virtual void bind_pipeline(RDD::PipelineID p_pipeline) = 0;
	void encode_push_constant_data(RDD::ShaderID p_shader, VectorView<uint32_t> p_data);

	void retain_resource(CFTypeRef p_resource);

#pragma mark - Render Commands

	virtual void render_bind_uniform_sets(VectorView<RDD::UniformSetID> p_uniform_sets, RDD::ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) = 0;
	virtual void render_clear_attachments(VectorView<RDD::AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) = 0;
	void render_set_viewport(VectorView<Rect2i> p_viewports);
	void render_set_scissor(VectorView<Rect2i> p_scissors);
	void render_set_blend_constants(const Color &p_constants);
	virtual void render_begin_pass(RDD::RenderPassID p_render_pass,
			RDD::FramebufferID p_frameBuffer,
			RDD::CommandBufferType p_cmd_buffer_type,
			const Rect2i &p_rect,
			VectorView<RDD::RenderPassClearValue> p_clear_values) = 0;
	virtual void render_next_subpass() = 0;
	virtual void render_draw(uint32_t p_vertex_count,
			uint32_t p_instance_count,
			uint32_t p_base_vertex,
			uint32_t p_first_instance) = 0;
	virtual void render_bind_vertex_buffers(uint32_t p_binding_count, const RDD::BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) = 0;
	virtual void render_bind_index_buffer(RDD::BufferID p_buffer, RDD::IndexBufferFormat p_format, uint64_t p_offset) = 0;

	virtual void render_draw_indexed(uint32_t p_index_count,
			uint32_t p_instance_count,
			uint32_t p_first_index,
			int32_t p_vertex_offset,
			uint32_t p_first_instance) = 0;

	virtual void render_draw_indexed_indirect(RDD::BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) = 0;
	virtual void render_draw_indexed_indirect_count(RDD::BufferID p_indirect_buffer, uint64_t p_offset, RDD::BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) = 0;
	virtual void render_draw_indirect(RDD::BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) = 0;
	virtual void render_draw_indirect_count(RDD::BufferID p_indirect_buffer, uint64_t p_offset, RDD::BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) = 0;

	virtual void render_end_pass() = 0;

#pragma mark - Compute Commands

	virtual void compute_begin_pass() = 0;
	virtual void compute_end_pass() = 0;
	virtual void compute_bind_uniform_sets(VectorView<RDD::UniformSetID> p_uniform_sets, RDD::ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) = 0;
	virtual void compute_dispatch(uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) = 0;
	virtual void compute_dispatch_indirect(RDD::BufferID p_indirect_buffer, uint64_t p_offset) = 0;

#pragma mark - Acceleration Structure Commands

	virtual void acceleration_structure_build(MDAccelerationStructure *p_acceleration_structure, MTL::Buffer *p_scratch_buffer) = 0;
	virtual void acceleration_structure_refit(MDAccelerationStructure *p_acceleration_structure, MTL::Buffer *p_scratch_buffer) = 0;
	virtual void acceleration_structure_compact(MDAccelerationStructure *p_source, MDAccelerationStructure *p_destination) = 0;

#pragma mark - Raytracing Commands

	/// Dispatches the bound compute-lane raytracing pipeline over a
	/// `p_width` x `p_height` x `p_depth` pixel grid (PATH_TRACER). The kernel is
	/// responsible for bounds-checking because threadgroups round up.
	virtual void trace_rays(uint32_t p_width, uint32_t p_height, uint32_t p_depth) = 0;

#pragma mark - Transfer

	virtual void resolve_texture(RDD::TextureID p_src_texture, RDD::TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, RDD::TextureID p_dst_texture, RDD::TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) = 0;
	virtual void clear_color_texture(RDD::TextureID p_texture, RDD::TextureLayout p_texture_layout, const Color &p_color, const RDD::TextureSubresourceRange &p_subresources) = 0;
	virtual void clear_depth_stencil_texture(RDD::TextureID p_texture, RDD::TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const RDD::TextureSubresourceRange &p_subresources) = 0;
	virtual void clear_buffer(RDD::BufferID p_buffer, uint64_t p_offset, uint64_t p_size) = 0;
	virtual void copy_buffer(RDD::BufferID p_src_buffer, RDD::BufferID p_dst_buffer, VectorView<RDD::BufferCopyRegion> p_regions) = 0;
	virtual void copy_texture(RDD::TextureID p_src_texture, RDD::TextureID p_dst_texture, VectorView<RDD::TextureCopyRegion> p_regions) = 0;
	virtual void copy_buffer_to_texture(RDD::BufferID p_src_buffer, RDD::TextureID p_dst_texture, VectorView<RDD::BufferTextureCopyRegion> p_regions) = 0;
	virtual void copy_texture_to_buffer(RDD::TextureID p_src_texture, RDD::BufferID p_dst_buffer, VectorView<RDD::BufferTextureCopyRegion> p_regions) = 0;

#pragma mark - Synchronization

	virtual void pipeline_barrier(BitField<RDD::PipelineStageBits> p_src_stages,
			BitField<RDD::PipelineStageBits> p_dst_stages,
			VectorView<RDD::MemoryAccessBarrier> p_memory_barriers,
			VectorView<RDD::BufferBarrier> p_buffer_barriers,
			VectorView<RDD::TextureBarrier> p_texture_barriers,
			VectorView<RDD::AccelerationStructureBarrier> p_acceleration_structure_barriers) = 0;

#pragma mark - Debugging

	virtual void begin_label(const char *p_label_name, const Color &p_color) = 0;
	virtual void end_label() = 0;
};

#pragma mark - Uniform Types

struct API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) UniformInfo {
	uint32_t binding;
	BitField<RDD::ShaderStage> active_stages;
	MTL::DataType dataType = MTL::DataTypeNone;
	MTL::BindingAccess access = MTL::BindingAccessReadOnly;
	MTL::ResourceUsage usage = 0;
	MTL::TextureType textureType = MTL::TextureType2D;
	uint32_t imageFormat = 0;
	uint32_t arrayLength = 0;
	bool isMultisampled = false;

	struct Indexes {
		uint32_t buffer = UINT32_MAX;
		uint32_t texture = UINT32_MAX;
		uint32_t sampler = UINT32_MAX;
	};
	Indexes slot;
	Indexes arg_buffer;

	enum class IndexType {
		SLOT,
		ARG,
	};

	_FORCE_INLINE_ Indexes &get_indexes(IndexType p_type) {
		switch (p_type) {
			case IndexType::SLOT:
				return slot;
			case IndexType::ARG:
				return arg_buffer;
			default:
				CRASH_NOW_MSG("Invalid IndexType");
		}
	}
};

struct API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) UniformSet {
	LocalVector<UniformInfo> uniforms;
	LocalVector<uint32_t> dynamic_uniforms;
	uint32_t buffer_size = 0;
	BitField<RDD::ShaderStage> active_stages = {};
	/// True when the set's trailing binding is an unbounded (runtime-sized)
	/// array; the argument buffer is then sized per uniform set, from the
	/// actual descriptor count, instead of `buffer_size` alone.
	bool has_unbounded_array = false;

	_FORCE_INLINE_ uint32_t argument_buffer_size(VectorView<RDD::BoundUniform> p_uniforms) const {
		if (!has_unbounded_array) {
			return buffer_size;
		}

		DEV_ASSERT(uniforms.size() == p_uniforms.size());
		uint32_t size = buffer_size;
		for (uint32_t i = 0; i < p_uniforms.size(); i++) {
			const UniformInfo &uniform = uniforms[i];
			if (uniform.arrayLength != UINT32_MAX) {
				continue;
			}
			uint32_t descriptor_count = MAX(p_uniforms[i].ids.size(), 1u);
			size = MAX(size, (uniform.arg_buffer.texture + descriptor_count) * (uint32_t)sizeof(uint64_t));
		}
		return size;
	}
};

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) DynamicOffsetLayout {
	struct Data {
		uint8_t offset : 4;
		uint8_t count : 4;
	};

	union {
		Data data[MAX_DYNAMIC_BUFFERS];
		uint64_t _val = 0;
	};

public:
	_FORCE_INLINE_ bool is_empty() const { return _val == 0; }

	_FORCE_INLINE_ uint32_t get_count(uint32_t p_set_index) const {
		return data[p_set_index].count;
	}

	_FORCE_INLINE_ uint32_t get_offset(uint32_t p_set_index) const {
		return data[p_set_index].offset;
	}

	_FORCE_INLINE_ void set_offset_count(uint32_t p_set_index, uint8_t p_offset, uint8_t p_count) {
		data[p_set_index].offset = p_offset;
		data[p_set_index].count = p_count;
	}

	_FORCE_INLINE_ uint32_t get_offset_index_shift(uint32_t p_set_index, uint32_t p_dynamic_index = 0) const {
		return (data[p_set_index].offset + p_dynamic_index) * 4u;
	}
};

#pragma mark - Shader Types

class MDLibrary; // Forward declaration for C++ code
struct ShaderCacheEntry; // Forward declaration for C++ code

enum class ShaderLoadStrategy {
	IMMEDIATE,
	LAZY,

	/// The default strategy is to load the shader immediately.
	DEFAULT = IMMEDIATE,
};

/// A Metal shader library.
class MDLibrary : public std::enable_shared_from_this<MDLibrary> {
protected:
	ShaderCacheEntry *_entry = nullptr;
#ifdef DEV_ENABLED
	NS::SharedPtr<NS::String> _original_source = nullptr;
#endif

	MDLibrary(ShaderCacheEntry *p_entry
#ifdef DEV_ENABLED
			,
			NS::String *p_source
#endif
	);

public:
	// Optional companion to a cached wavefront shader, shared by all its specializations.
	NS::SharedPtr<NS::String> secondary_source;
	bool has_dedicated_secondary = false;
	bool short_secondary_payload = false;
	NS::SharedPtr<NS::String> grouped_shade_source;
	bool has_native_shadows = false;
	MTL::LanguageVersion secondary_version = {};

	virtual ~MDLibrary();

	virtual MTL::Library *get_library() = 0;
	virtual NS::Error *get_error() = 0;
	virtual void set_label(NS::String *p_label);
#ifdef DEV_ENABLED
	NS::String *get_original_source() const { return _original_source.get(); }
#endif

	static std::shared_ptr<MDLibrary> create(ShaderCacheEntry *p_entry,
			MTL::Device *p_device,
			NS::String *p_source,
			MTL::CompileOptions *p_options,
			ShaderLoadStrategy p_strategy);

	static std::shared_ptr<MDLibrary> create(ShaderCacheEntry *p_entry,
			MTL::Device *p_device,
#ifdef DEV_ENABLED
			NS::String *p_source,
#endif
			dispatch_data_t p_data);
};

/// A cache entry for a Metal shader library.
struct ShaderCacheEntry {
	RenderingDeviceDriverMetal &owner;
	/// A hash of the Metal shader source code.
	SHA256Digest key;
	CharString name;
	RDC::ShaderStage stage = RDC::SHADER_STAGE_VERTEX;
	/// Weak reference to the library; allows cache lookup without preventing cleanup.
	std::weak_ptr<MDLibrary> library;

	/// Notify the cache that this entry is no longer needed.
	void notify_free();

	ShaderCacheEntry(RenderingDeviceDriverMetal &p_owner, SHA256Digest p_key) :
			owner(p_owner), key(p_key) {
	}
	~ShaderCacheEntry() = default;
};

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDShader {
public:
	CharString name;
	Vector<UniformSet> sets;
	struct {
		MetalPushConstantBinding stage_binding;
		uint32_t size = 0;
	} push_constants;
	DynamicOffsetLayout dynamic_offset_layout;
	bool uses_argument_buffers = true;

	MDShader(CharString p_name, Vector<UniformSet> p_sets, bool p_uses_argument_buffers) :
			name(p_name), sets(p_sets), uses_argument_buffers(p_uses_argument_buffers) {}
	virtual ~MDShader() = default;
};

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDComputeShader final : public MDShader {
public:
	MTL::Size local = {};

	std::shared_ptr<MDLibrary> kernel;

	MDComputeShader(CharString p_name, Vector<UniformSet> p_sets, bool p_uses_argument_buffers, std::shared_ptr<MDLibrary> p_kernel);
};

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDRenderShader final : public MDShader {
public:
	bool needs_view_mask_buffer = false;

	std::shared_ptr<MDLibrary> vert;
	std::shared_ptr<MDLibrary> frag;

	MDRenderShader(CharString p_name,
			Vector<UniformSet> p_sets,
			bool p_needs_view_mask_buffer,
			bool p_uses_argument_buffers,
			std::shared_ptr<MDLibrary> p_vert, std::shared_ptr<MDLibrary> p_frag);
};

#pragma mark - Uniform Set

enum StageResourceUsage : uint32_t {
	ResourceUnused = 0,
	VertexRead = (MTL::ResourceUsageRead << RDD::SHADER_STAGE_VERTEX * 2),
	VertexWrite = (MTL::ResourceUsageWrite << RDD::SHADER_STAGE_VERTEX * 2),
	FragmentRead = (MTL::ResourceUsageRead << RDD::SHADER_STAGE_FRAGMENT * 2),
	FragmentWrite = (MTL::ResourceUsageWrite << RDD::SHADER_STAGE_FRAGMENT * 2),
	TesselationControlRead = (MTL::ResourceUsageRead << RDD::SHADER_STAGE_TESSELATION_CONTROL * 2),
	TesselationControlWrite = (MTL::ResourceUsageWrite << RDD::SHADER_STAGE_TESSELATION_CONTROL * 2),
	TesselationEvaluationRead = (MTL::ResourceUsageRead << RDD::SHADER_STAGE_TESSELATION_EVALUATION * 2),
	TesselationEvaluationWrite = (MTL::ResourceUsageWrite << RDD::SHADER_STAGE_TESSELATION_EVALUATION * 2),
	ComputeRead = (MTL::ResourceUsageRead << RDD::SHADER_STAGE_COMPUTE * 2),
	ComputeWrite = (MTL::ResourceUsageWrite << RDD::SHADER_STAGE_COMPUTE * 2),
};

typedef LocalVector<MTL::Resource *> ResourceVector;
typedef HashMap<StageResourceUsage, ResourceVector> ResourceUsageMap;

_FORCE_INLINE_ StageResourceUsage &operator|=(StageResourceUsage &p_a, uint32_t p_b) {
	p_a = StageResourceUsage(uint32_t(p_a) | p_b);
	return p_a;
}

_FORCE_INLINE_ StageResourceUsage stage_resource_usage(RDC::ShaderStage p_stage, MTL::ResourceUsage p_usage) {
	return StageResourceUsage(p_usage << (p_stage * 2));
}

_FORCE_INLINE_ MTL::ResourceUsage resource_usage_for_stage(StageResourceUsage p_usage, RDC::ShaderStage p_stage) {
	return MTL::ResourceUsage((p_usage >> (p_stage * 2)) & 0b11);
}

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDUniformSet {
public:
	MetalBuffer arg_buffer;
	Vector<uint8_t> arg_buffer_data; // Stored for dynamic uniform sets.
	ResourceUsageMap usage_to_resources; // Used by Metal 3 for resource tracking.
	Vector<RDD::BoundUniform> uniforms;
	SafeFlag ray_texture_prefetch_pending;
};

#pragma mark - Pipeline Types

enum class MDPipelineType {
	None,
	Render,
	Compute,
	Raytracing,
};

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDPipeline {
public:
	MDPipelineType type;

	virtual MTL::ComputePipelineState *get_compute_pipeline_state() const { return nullptr; }
	virtual MDShader *get_compute_shader() const { return nullptr; }
	virtual MTL::Size get_threads_per_threadgroup() const { return {}; }

	explicit MDPipeline(MDPipelineType p_type) :
			type(p_type) {}
	virtual ~MDPipeline() = default;
};

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDRenderPipeline final : public MDPipeline {
public:
	NS::SharedPtr<MTL::RenderPipelineState> state;
	SampleCount sample_count = SampleCount1;

	struct RasterState {
		MTL::DepthStencilState *depth_stencil = nullptr;
		MTL::CullMode cull_mode = MTL::CullModeNone;
		MTL::TriangleFillMode fill_mode = MTL::TriangleFillModeFill;
		MTL::DepthClipMode clip_mode = MTL::DepthClipModeClip;
		MTL::Winding winding = MTL::WindingClockwise;
		MTL::PrimitiveType render_primitive = MTL::PrimitiveTypePoint;

		struct {
			bool enabled = false;
		} depth_test;

		struct DepthBias {
			bool enabled = false;
			float depth_bias = 0.0;
			float slope_scale = 0.0;
			float clamp = 0.0;

			template <typename T>
			_FORCE_INLINE_ void apply(T *p_enc) const {
				if (enabled) {
					p_enc->setDepthBias(depth_bias, slope_scale, clamp);
				} else {
					// When disabled, the bias must be returned to the default value.
					p_enc->setDepthBias(0.0, 0.0, 0.0);
				}
			}

			_FORCE_INLINE_ bool operator==(const DepthBias &p_rhs) const {
				if (!enabled && !p_rhs.enabled) {
					return true;
				}
				return enabled == p_rhs.enabled && depth_bias == p_rhs.depth_bias &&
						slope_scale == p_rhs.slope_scale && clamp == p_rhs.clamp;
			}

			_FORCE_INLINE_ bool operator!=(const DepthBias &p_rhs) const {
				return !(*this == p_rhs);
			}
		} depth_bias;

		struct Stencil {
			bool enabled = false;
			uint32_t front_reference = 0;
			uint32_t back_reference = 0;

			template <typename T>
			_FORCE_INLINE_ void apply(T *p_enc) const {
				if (!enabled) {
					return;
				}
				p_enc->setStencilReferenceValues(front_reference, back_reference);
			}

			_FORCE_INLINE_ bool operator==(const Stencil &p_rhs) const {
				return front_reference == p_rhs.front_reference && back_reference == p_rhs.back_reference;
			}

			_FORCE_INLINE_ bool operator!=(const Stencil &p_rhs) const {
				return !(*this == p_rhs);
			}
		} stencil;

		struct Blend {
			bool enabled = false;
			float r = 0.0;
			float g = 0.0;
			float b = 0.0;
			float a = 0.0;

			template <typename T>
			_FORCE_INLINE_ void apply(T *p_enc) const {
				p_enc->setBlendColor(r, g, b, a);
			}

			_FORCE_INLINE_ void set_color(const Color &p_color) {
				r = p_color.r;
				g = p_color.g;
				b = p_color.b;
				a = p_color.a;
			}

			_FORCE_INLINE_ bool operator==(const Blend &p_rhs) const {
				return r == p_rhs.r && g == p_rhs.g && b == p_rhs.b && a == p_rhs.a;
			}

			_FORCE_INLINE_ bool operator!=(const Blend &p_rhs) const {
				return !(*this == p_rhs);
			}
		} blend;

		template <typename T>
		_FORCE_INLINE_ void apply(T *p_enc, RasterState &r_last) const {
			if (depth_stencil != r_last.depth_stencil) {
				p_enc->setDepthStencilState(depth_stencil);
				r_last.depth_stencil = depth_stencil;
			}
			if (cull_mode != r_last.cull_mode) {
				p_enc->setCullMode(cull_mode);
				r_last.cull_mode = cull_mode;
			}
			if (fill_mode != r_last.fill_mode) {
				p_enc->setTriangleFillMode(fill_mode);
				r_last.fill_mode = fill_mode;
			}
			if (clip_mode != r_last.clip_mode) {
				p_enc->setDepthClipMode(clip_mode);
				r_last.clip_mode = clip_mode;
			}
			if (winding != r_last.winding) {
				p_enc->setFrontFacingWinding(winding);
				r_last.winding = winding;
			}
			if (depth_bias != r_last.depth_bias) {
				depth_bias.apply(p_enc);
				r_last.depth_bias = depth_bias;
			}
			if (stencil.enabled && stencil != r_last.stencil) {
				stencil.apply(p_enc);
				r_last.stencil = stencil;
			}
			if (blend != r_last.blend) {
				blend.apply(p_enc);
				r_last.blend = blend;
			}
		}
	};

	RasterState raster_state;
	NS::SharedPtr<MTL::DepthStencilState> depth_stencil;

	MDRenderShader *shader = nullptr;

	MDRenderPipeline() :
			MDPipeline(MDPipelineType::Render) {}
	~MDRenderPipeline() override = default;
};

class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDComputePipeline final : public MDPipeline {
public:
	NS::SharedPtr<MTL::ComputePipelineState> state;
	struct {
		MTL::Size local = {};
	} compute_state;

	MDComputeShader *shader = nullptr;

	explicit MDComputePipeline(NS::SharedPtr<MTL::ComputePipelineState> p_state) :
			MDPipeline(MDPipelineType::Compute), state(std::move(p_state)) {}

	MTL::ComputePipelineState *get_compute_pipeline_state() const final { return state.get(); }
	MDShader *get_compute_shader() const final { return shader; }
	MTL::Size get_threads_per_threadgroup() const final { return compute_state.local; }
	~MDComputePipeline() final = default;
};

/*! A compute-backed ray-tracing pipeline and Godot shader-group translation.
 *
 * Metal has no dedicated ray-tracing pipeline object; tracing runs as a compute
 * dispatch whose kernel uses a ray query or the MSL intersector. Godot's Vulkan-
 * shaped shader groups are retained as small, deterministic records. Triangle
 * groups share Metal's system opaque-triangle intersection function; procedural
 * groups reserve stable table slots for the compute lowering supplied by PATH_TRACER.
 */
class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDRaytracingPipeline final : public MDPipeline {
public:
	enum class ShaderGroupType : uint32_t {
		RAYGEN,
		MISS,
		TRIANGLE_HIT,
		PROCEDURAL_HIT,
		EMPTY_HIT,
	};

	enum class IntersectionFunctionType : uint32_t {
		OPAQUE_TRIANGLE,
		PROCEDURAL,
	};

	struct ShaderGroup {
		ShaderGroupType type = ShaderGroupType::EMPTY_HIT;
		uint32_t general_shader_index = UINT32_MAX;
		uint32_t closest_hit_shader_index = UINT32_MAX;
		uint32_t any_hit_shader_index = UINT32_MAX;
		uint32_t intersection_shader_index = UINT32_MAX;
		uint32_t intersection_function_table_index = UINT32_MAX;
	};

	struct IntersectionFunction {
		IntersectionFunctionType type = IntersectionFunctionType::OPAQUE_TRIANGLE;
		uint32_t shader_index = UINT32_MAX;
	};

	// Metal has no opaque Vulkan-style shader-group handle. These records are
	// copied into Godot's compatibility SBT buffers and consumed as stable table
	// indices by the compute lowering.
	struct ShaderGroupHandle {
		static constexpr uint32_t MAGIC = 0x4d525447; // "MRTG".
		uint32_t magic = MAGIC;
		uint32_t group_index = UINT32_MAX;
		uint32_t intersection_function_table_index = UINT32_MAX;
		ShaderGroupType type = ShaderGroupType::EMPTY_HIT;
	};

	static constexpr uint32_t SHADER_GROUP_HANDLE_SIZE = sizeof(ShaderGroupHandle);
	static constexpr uint32_t SHADER_GROUP_HANDLE_ALIGNMENT = alignof(ShaderGroupHandle);
	static constexpr uint32_t SHADER_GROUP_BASE_ALIGNMENT = 16;

	static constexpr uint32_t TRACE_PIXEL_SIZE_BYTES = 4;
	static constexpr uint32_t TRACE_TLAS_BUFFER_INDEX = 0;
	static constexpr uint32_t TRACE_OUTPUT_BUFFER_INDEX = 1;
	static constexpr uint32_t TRACE_CONSTANTS_BUFFER_INDEX = 2;
	static constexpr uint32_t TRACE_INTERSECTION_TABLE_BUFFER_INDEX = 3;

	/// Compute pipeline that hosts the trace kernel (raygen equivalent).
	NS::SharedPtr<MTL::ComputePipelineState> state;
	/// Pipeline-specific table. TRACE_KERNEL installs Metal's opaque-triangle function at
	/// index zero; custom procedural intersection functions remain a later step.
	NS::SharedPtr<MTL::IntersectionFunctionTable> intersection_function_table;
	uint32_t intersection_function_count = 0;

	Vector<ShaderGroup> shader_groups;
	Vector<IntersectionFunction> intersection_functions;
	uint32_t raygen_group_count = 0;
	uint32_t miss_group_count = 0;
	uint32_t hit_group_count = 0;
	// Metal has no pipeline recursion limit. This is the software recursion
	// budget which the compute-lane kernel must enforce explicitly.
	uint32_t max_trace_recursion_depth = 0;
	// True when the ray-generation group is a re-expressed ray-query compute
	// kernel supplied by the engine (PATH_TRACER) rather than an RT-pipeline stage.
	bool uses_compute_lane = false;
	MDShader *shader = nullptr;
	MTL::Size threads_per_threadgroup = MTL::Size(8, 8, 1);

	bool configure_shader_groups(VectorView<RDD::PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<RDD::HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, String *r_error = nullptr);
	bool get_shader_group_handles(uint32_t p_group_index_offset, VectorView<uint32_t> p_group_indices, uint8_t *r_data, uint32_t p_data_stride_bytes, String *r_error = nullptr) const;

	/// Creates the backend-owned TRACE_KERNEL kernel and its intersection-function table.
	bool create_trace_one_ray(MTL::Device *p_device, String *r_error = nullptr);
	/// Encodes a 2D image dispatch. Each output pixel is four bytes (RGBA8).
	bool encode_trace_one_ray(MTL::ComputeCommandEncoder *p_encoder, MTL::AccelerationStructure *p_tlas, MTL::Buffer *p_output_buffer, uint32_t p_width, uint32_t p_height) const;

	static MTL::Size resolve_trace_threads(const String &p_override, MTL::Size p_reflected, MTL::Size p_max_dimensions, NS::UInteger p_max_threads);
	static NS::UInteger trace_thread_limit(const String &p_limit, MTL::Size p_local, NS::UInteger p_max_threads);

#ifdef DEBUG_ENABLED
	NS::SharedPtr<MTL::ComputePipelineState> secondary_reference;
#endif
	NS::SharedPtr<MTL::ComputePipelineState> grouped_shade;
	NS::SharedPtr<MTL::IntersectionFunctionTable> grouped_table;
	void try_grouped_shade(MTL::Device *p_device, const MDLibrary &p_library, uint32_t p_flags);
	NS::SharedPtr<MTL::ComputePipelineState> dedicated_secondary;
	NS::SharedPtr<MTL::IntersectionFunctionTable> dedicated_table;
	static bool supports_native_secondary(uint32_t p_flags);
	bool try_native_secondary(MTL::Device *p_device, const MDLibrary &p_library, uint32_t p_flags, MTL::Size p_local);

	/// Creates the compute pipeline state for a PATH_TRACER compute-lane kernel. The
	/// function is the engine's re-expressed ray-query compute entry point and
	/// `p_local` its reflected workgroup size. Ray-query kernels use no
	/// intersection-function table.
	bool create_compute_lane(MTL::Device *p_device, MTL::Function *p_function, MTL::Size p_local, String *r_error = nullptr);

	bool is_valid() const {
		if (uses_compute_lane) {
			return state.get() != nullptr;
		}
		return state && intersection_function_table && intersection_function_count > 0;
	}

	MTL::ComputePipelineState *get_compute_pipeline_state() const final { return state.get(); }
	MDShader *get_compute_shader() const final { return shader; }
	MTL::Size get_threads_per_threadgroup() const final { return threads_per_threadgroup; }

	MDRaytracingPipeline() :
			MDPipeline(MDPipelineType::Raytracing) {}
	~MDRaytracingPipeline() final = default;
};

static_assert(sizeof(MDRaytracingPipeline::ShaderGroupHandle) == 16, "Metal RT shader-group handles must remain stable 16-byte records.");

#pragma mark - Acceleration Structures

/*! Backend state for one Godot acceleration structure (BLAS or TLAS). */
class API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0), visionos(2.0)) MDAccelerationStructure {
public:
	enum class Type : uint8_t {
		BLAS,
		TLAS,
	};

	Type type;
	/// A `PrimitiveAccelerationStructureDescriptor` for a BLAS or an
	/// `InstanceAccelerationStructureDescriptor` for a TLAS. Retains any geometry
	/// buffers it references.
	NS::SharedPtr<MTL::AccelerationStructureDescriptor> descriptor;
	/// Native acceleration structure.
	NS::SharedPtr<MTL::AccelerationStructure> accel;
	/// Bytes required for the native acceleration-structure allocation.
	uint64_t acceleration_structure_size = 0;
	/// Scratch bytes required for a clean build.
	uint64_t build_scratch_size = 0;
	/// Scratch bytes required for an in-place refit.
	uint64_t refit_scratch_size = 0;
	/// Scratch bytes required to build (and refit, when allowed) this structure.
	uint64_t scratch_size = 0;
	/// Shared result buffer populated after builds that request compaction.
	NS::SharedPtr<MTL::Buffer> compacted_size_buffer;
	struct CompletionState {
		std::atomic<uint64_t> requested_build{ 0 };
		std::atomic<uint64_t> completed_build{ 0 };
		std::atomic<uint64_t> requested_compaction{ 0 };
		std::atomic<uint64_t> completed_compaction{ 0 };
	};
	std::shared_ptr<CompletionState> completion_state = std::make_shared<CompletionState>();
	BitField<RDD::AccelerationStructureFlagBits> flags = {};
	/// True after a build has been encoded, allowing a later in-place refit.
	bool build_encoded = false;
	/// True when the structure exceeds Metal's standard limits and was built
	/// with MTLAccelerationStructureUsageExtendedLimits. Tracing such a
	/// hierarchy requires the `extended_limits` intersection tag in every MSL
	/// intersector / intersection_query; see the coherence gate in
	/// prepare_tlas_build().
	bool extended_limits = false;

	// Standard (non-extended) Metal acceleration-structure limits. Exceeding
	// any of them requires ExtendedLimits usage on the build and the matching
	// `extended_limits` intersection tag on the trace side.
	static constexpr uint64_t STANDARD_LIMIT_MAX_PRIMITIVES = 1ull << 28;
	static constexpr uint64_t STANDARD_LIMIT_MAX_GEOMETRIES = 1ull << 24;
	static constexpr uint64_t STANDARD_LIMIT_MAX_INSTANCES = 1ull << 24;
	static constexpr uint32_t STANDARD_LIMIT_VISIBILITY_MASK_BITS = 8;

	// TLAS only.
	uint32_t max_instance_count = 0;
	/// TLAS only: unique primitive structures referenced by the last prepared
	/// build. Metal requires them to be made resident (useResource) on any
	/// encoder that intersects this TLAS; the descriptor's BLAS array retains
	/// the objects these raw pointers reference.
	LocalVector<MTL::AccelerationStructure *> resident_blases;

	bool uses_transient_scratch() const {
		return type == Type::BLAS && descriptor.get() && !flags.has_flag(RDD::ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT);
	}

	static MTL::AccelerationStructureUsage usage_from_flags(BitField<RDD::AccelerationStructureFlagBits> p_flags) {
		MTL::AccelerationStructureUsage usage = MTL::AccelerationStructureUsageNone;
		if (p_flags.has_flag(RDD::ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT)) {
			usage |= MTL::AccelerationStructureUsageRefit;
		}
		if (p_flags.has_flag(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT)) {
			usage |= MTL::AccelerationStructureUsagePreferFastBuild;
		}
		// Static-AS fast-trace policy (mirrors Blender's Apple-maintained
		// backend): only an immutable AS that doesn't prefer fast build maps
		// PREFER_FAST_TRACE to PreferFastIntersection. The usage exists from
		// macOS 26 / iOS 26; older OS releases keep the previous behavior.
		if (usage == MTL::AccelerationStructureUsageNone && p_flags.has_flag(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT)) {
			if (__builtin_available(macOS 26.0, iOS 26.0, tvOS 26.0, *)) {
				usage |= MTL::AccelerationStructureUsagePreferFastIntersection;
			}
		}
		return usage;
	}

	static uint64_t required_scratch_size(const MTL::AccelerationStructureSizes &p_sizes, BitField<RDD::AccelerationStructureFlagBits> p_flags) {
		uint64_t size = p_sizes.buildScratchBufferSize;
		if (p_flags.has_flag(RDD::ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT)) {
			size = MAX(size, p_sizes.refitScratchBufferSize);
		}
		return size;
	}

	bool allocate(MTL::Device *p_device) {
		accel = NS::TransferPtr(p_device->newAccelerationStructure(acceleration_structure_size));
		if (!accel) {
			return false;
		}

		if (flags.has_flag(RDD::ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT)) {
			compacted_size_buffer = NS::TransferPtr(p_device->newBuffer(sizeof(uint64_t), MTL::ResourceStorageModeShared));
			if (!compacted_size_buffer) {
				accel.reset();
				return false;
			}
			*static_cast<uint64_t *>(compacted_size_buffer->contents()) = 0;
		}

		return true;
	}

	uint64_t encode_build(MTL::AccelerationStructureCommandEncoder *p_encoder, MTL::Buffer *p_scratch_buffer) {
		const uint64_t generation = completion_state->requested_build.fetch_add(1, std::memory_order_relaxed) + 1;
		p_encoder->buildAccelerationStructure(accel.get(), descriptor.get(), p_scratch_buffer, 0);
		if (compacted_size_buffer) {
			if (__builtin_available(macOS 12.0, iOS 15.0, tvOS 15.0, *)) {
				// Explicit 64-bit result. The legacy selector writes 32 bits; the
				// buffer is a zero-initialized 8-byte allocation, so the 64-bit
				// read in get_compacted_size() is correct for both variants on
				// this little-endian platform.
				p_encoder->writeCompactedAccelerationStructureSize(accel.get(), compacted_size_buffer.get(), 0, MTL::DataTypeULong);
			} else {
				p_encoder->writeCompactedAccelerationStructureSize(accel.get(), compacted_size_buffer.get(), 0);
			}
		}
		build_encoded = true;
		return generation;
	}

	uint64_t encode_compact_into(MTL::AccelerationStructureCommandEncoder *p_encoder, MDAccelerationStructure *p_destination) const {
		const uint64_t generation = p_destination->completion_state->requested_compaction.fetch_add(1, std::memory_order_relaxed) + 1;
		p_encoder->copyAndCompactAccelerationStructure(accel.get(), p_destination->accel.get());
		p_destination->build_encoded = true;
		p_destination->inherit_compaction_metadata_from(*this);
		return generation;
	}

	void encode_refit(MTL::AccelerationStructureCommandEncoder *p_encoder, MTL::Buffer *p_scratch_buffer) {
		p_encoder->refitAccelerationStructure(accel.get(), descriptor.get(), accel.get(), p_scratch_buffer, 0);
	}

	/// Configures a TLAS descriptor from Godot's persistently mapped instance
	/// records. The first 64 bytes of each record are consumed directly by Metal;
	/// the remaining metadata resolves Godot BLAS handles to descriptor-array
	/// indices. Returns false when the record range or a referenced BLAS is invalid.
	bool prepare_tlas_build(MTL::Buffer *p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count);

	/// Returns zero until a compaction-size-enabled build has completed.
	uint64_t get_compacted_size() const {
		if (!compacted_size_buffer || !compacted_size_buffer->contents()) {
			return 0;
		}
		const uint64_t requested = completion_state->requested_build.load(std::memory_order_acquire);
		if (requested == 0 || completion_state->completed_build.load(std::memory_order_acquire) < requested) {
			return 0;
		}
		return *static_cast<const uint64_t *>(compacted_size_buffer->contents());
	}

	bool is_compaction_complete() const {
		const uint64_t requested = completion_state->requested_compaction.load(std::memory_order_acquire);
		return requested != 0 && completion_state->completed_compaction.load(std::memory_order_acquire) >= requested;
	}

	void inherit_compaction_metadata_from(const MDAccelerationStructure &p_source) {
		flags = p_source.flags;
		extended_limits = p_source.extended_limits;
	}

	MDAccelerationStructure(Type p_type, NS::SharedPtr<MTL::AccelerationStructureDescriptor> p_descriptor, const MTL::AccelerationStructureSizes &p_sizes, BitField<RDD::AccelerationStructureFlagBits> p_flags, uint32_t p_max_instance_count = 0) :
			type(p_type),
			descriptor(std::move(p_descriptor)),
			acceleration_structure_size(p_sizes.accelerationStructureSize),
			build_scratch_size(p_sizes.buildScratchBufferSize),
			refit_scratch_size(p_sizes.refitScratchBufferSize),
			scratch_size(required_scratch_size(p_sizes, p_flags)),
			flags(p_flags),
			max_instance_count(p_max_instance_count) {}

	/// Compacted-copy destination: a bare allocation with no descriptor. It is
	/// populated by copyAndCompact and must never be built or refit directly.
	MDAccelerationStructure(Type p_type, uint64_t p_size) :
			type(p_type),
			acceleration_structure_size(p_size) {}
};

/*! CPU-written instance record used by the Metal TLAS build path.
 *
 * Metal's macOS 11 instance descriptor identifies a BLAS by an index into an
 * NSArray supplied on the TLAS descriptor. Godot instead gives the instance
 * writer a backend BLAS handle before a particular TLAS is known. The native
 * descriptor occupies the leading bytes and backend-only metadata follows it.
 * A 128-byte stride keeps every RenderingDevice suballocation aligned to
 * Metal's required 64-byte instanceDescriptorBufferOffset.
 *
 * The record's native prefix is the 68-byte UserID descriptor
 * (`MTL::AccelerationStructureUserIDInstanceDescriptor`), whose first 64 bytes
 * are identical to the default descriptor. `user_id` carries Godot's instance
 * custom index so the PATH_TRACER ray-query compute lane can read it through
 * `rayQueryGetIntersectionInstanceCustomIndexEXT` (SPIRV-Cross lowers it to
 * MSL `user_instance_id`). Consuming the field requires the TLAS descriptor
 * type to be UserID, which `tlas_create()` selects on macOS 12+; at the
 * macOS 11 floor Metal reads only the default 64-byte prefix and the field
 * stays inert metadata.
 */
struct MDAccelerationStructureInstance {
	// Binary-compatible prefix with MTL::AccelerationStructureUserIDInstanceDescriptor
	// (and, for the first 64 bytes, MTL::AccelerationStructureInstanceDescriptor).
	float transformation_matrix[12] = {};
	uint32_t options = 0;
	uint32_t mask = 0;
	uint32_t intersection_function_table_offset = 0;
	uint32_t acceleration_structure_index = 0;
	uint32_t user_id = 0;

	// Godot-to-Metal build metadata, ignored by Metal because of the stride.
	uint32_t requested_mask = 0;
	MDAccelerationStructure *blas = nullptr;
	uint32_t reserved[12] = {};

	bool write(const RDD::AccelerationStructureInstance &p_instance) {
		constexpr uint32_t valid_options =
				RDD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT |
				RDD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FLIP_FACING_BIT |
				RDD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT |
				RDD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_NO_OPAQUE_BIT;

		const uint32_t instance_options = static_cast<uint32_t>(p_instance.flags);
		if (!p_instance.transform.is_finite() || (instance_options & ~valid_options) != 0) {
			return false;
		}
		if ((instance_options & RDD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT) != 0 &&
				(instance_options & RDD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_NO_OPAQUE_BIT) != 0) {
			return false;
		}

		MDAccelerationStructure *blas_info = reinterpret_cast<MDAccelerationStructure *>(p_instance.blas.id);
		if (blas_info != nullptr && blas_info->type != MDAccelerationStructure::Type::BLAS) {
			return false;
		}

		float packed_transform[12] = {};
		for (uint32_t column = 0; column < 3; column++) {
			for (uint32_t row = 0; row < 3; row++) {
				const float component = p_instance.transform.basis.rows[row][column];
				if (!Math::is_finite(component)) {
					return false;
				}
				packed_transform[column * 3 + row] = component;
			}
		}
		for (uint32_t row = 0; row < 3; row++) {
			const float component = p_instance.transform.origin[row];
			if (!Math::is_finite(component)) {
				return false;
			}
			packed_transform[9 + row] = component;
		}

		*this = MDAccelerationStructureInstance();
		memcpy(transformation_matrix, packed_transform, sizeof(packed_transform));
		options = instance_options;
		mask = blas_info != nullptr ? p_instance.mask : 0;
		intersection_function_table_offset = p_instance.hit_sbt_offset;
		user_id = p_instance.id;
		blas = blas_info;
		requested_mask = p_instance.mask;
		return true;
	}
};

static_assert(sizeof(MTL::AccelerationStructureInstanceDescriptor) == 64, "Unexpected native Metal instance descriptor size.");
static_assert(sizeof(MTL::AccelerationStructureUserIDInstanceDescriptor) == 68, "Unexpected native Metal user-ID instance descriptor size.");
static_assert(offsetof(MDAccelerationStructureInstance, options) == offsetof(MTL::AccelerationStructureUserIDInstanceDescriptor, options));
static_assert(offsetof(MDAccelerationStructureInstance, mask) == offsetof(MTL::AccelerationStructureUserIDInstanceDescriptor, mask));
static_assert(offsetof(MDAccelerationStructureInstance, intersection_function_table_offset) == offsetof(MTL::AccelerationStructureUserIDInstanceDescriptor, intersectionFunctionTableOffset));
static_assert(offsetof(MDAccelerationStructureInstance, acceleration_structure_index) == offsetof(MTL::AccelerationStructureUserIDInstanceDescriptor, accelerationStructureIndex));
static_assert(offsetof(MDAccelerationStructureInstance, user_id) == offsetof(MTL::AccelerationStructureUserIDInstanceDescriptor, userID));
static_assert(sizeof(MDAccelerationStructureInstance) == 128, "Metal TLAS instance records must preserve 64-byte suballocation alignment.");

inline bool MDAccelerationStructure::prepare_tlas_build(MTL::Buffer *p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count) {
	if (type != Type::TLAS || p_instance_buffer == nullptr || p_instance_buffer->contents() == nullptr || p_instance_count > max_instance_count) {
		return false;
	}
	if ((p_instance_offset % 64) != 0) {
		return false;
	}

	const uint64_t records_size = uint64_t(p_instance_count) * sizeof(MDAccelerationStructureInstance);
	if (p_instance_offset > p_instance_buffer->length() || records_size > p_instance_buffer->length() - p_instance_offset) {
		return false;
	}

	LocalVector<MDAccelerationStructureInstance> instances;
	instances.resize(p_instance_count);
	const uint8_t *instance_bytes = static_cast<const uint8_t *>(p_instance_buffer->contents()) + p_instance_offset;
	for (uint32_t i = 0; i < p_instance_count; i++) {
		memcpy(&instances[i], instance_bytes + (i * sizeof(MDAccelerationStructureInstance)), sizeof(MDAccelerationStructureInstance));
		MDAccelerationStructure *blas_info = instances[i].blas;
		// Visibility masks stay within the standard 8-bit limit; RenderingDevice
		// carries them as uint8, so extended 16-bit masks are never produced.
		if (instances[i].requested_mask > UINT8_MAX ||
				(blas_info != nullptr && (blas_info->type != Type::BLAS || !blas_info->accel || !blas_info->build_encoded))) {
			return false;
		}
		// Coherence gate (ACCELERATION_LIMITS): the compiled MSL (SPIRV-Cross ray query and the
		// intersector lowering) does not declare the `extended_limits`
		// intersection tag, so tracing an extended-limits structure would be
		// undefined. Oversized structures build correctly but are refused here
		// with an explicit reason instead of corrupting traversal.
		if (blas_info != nullptr && blas_info->extended_limits) {
			WARN_PRINT_ONCE("Metal RT: a BLAS exceeds the standard acceleration-structure limits (built with ExtendedLimits); tracing it requires extended_limits shader support that is not implemented yet, so the TLAS build is refused.");
			return false;
		}
	}
	if (extended_limits) {
		WARN_PRINT_ONCE("Metal RT: the TLAS exceeds the standard instance limit (built with ExtendedLimits); tracing it requires extended_limits shader support that is not implemented yet, so the TLAS build is refused.");
		return false;
	}

	MDAccelerationStructure *fallback_blas = nullptr;
	for (const MDAccelerationStructureInstance &instance : instances) {
		if (instance.blas != nullptr) {
			fallback_blas = instance.blas;
			break;
		}
	}

	MTL::InstanceAccelerationStructureDescriptor *tlas_descriptor = static_cast<MTL::InstanceAccelerationStructureDescriptor *>(descriptor.get());
	tlas_descriptor->setInstanceDescriptorBuffer(p_instance_buffer);
	tlas_descriptor->setInstanceDescriptorBufferOffset(p_instance_offset);
	tlas_descriptor->setInstanceDescriptorStride(sizeof(MDAccelerationStructureInstance));

	resident_blases.clear();

	if (fallback_blas == nullptr) {
		// A collection of null Godot instances is semantically an empty TLAS.
		tlas_descriptor->setInstanceCount(0);
		tlas_descriptor->setInstancedAccelerationStructures(NS::Array::array());
		return true;
	}

	// Metal indexes this table separately from the instance records. Reuse
	// each BLAS slot in first-use order, even for masked null instances.
	HashMap<MTL::AccelerationStructure *, uint32_t> blas_indices;
	LocalVector<NS::Object *> instanced_acceleration_structures;
	uint8_t *writable_instance_bytes = static_cast<uint8_t *>(p_instance_buffer->contents()) + p_instance_offset;
	for (uint32_t i = 0; i < p_instance_count; i++) {
		MDAccelerationStructureInstance &instance = instances[i];
		MDAccelerationStructure *blas_info = instance.blas != nullptr ? instance.blas : fallback_blas;
		MTL::AccelerationStructure *blas = blas_info->accel.get();
		const uint32_t *slot = blas_indices.getptr(blas);
		if (slot) {
			instance.acceleration_structure_index = *slot;
		} else {
			instance.acceleration_structure_index = resident_blases.size();
			blas_indices.insert(blas, instance.acceleration_structure_index);
			resident_blases.push_back(blas);
			instanced_acceleration_structures.push_back(blas);
		}
		instance.mask = instance.blas != nullptr ? instance.requested_mask : 0;
		memcpy(writable_instance_bytes + (i * sizeof(MDAccelerationStructureInstance)), &instance, sizeof(MDAccelerationStructureInstance));
	}

	NS::Array *blas_array = NS::Array::array(instanced_acceleration_structures.ptr(), instanced_acceleration_structures.size());
	tlas_descriptor->setInstanceCount(p_instance_count);
	tlas_descriptor->setInstancedAccelerationStructures(blas_array);
	return true;
}
