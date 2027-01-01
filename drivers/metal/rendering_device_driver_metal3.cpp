/**************************************************************************/
/*  rendering_device_driver_metal3.cpp                                    */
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

#include "rendering_device_driver_metal3.h"

#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/string/ustring.h"
#include "drivers/metal/pixel_formats.h"
#include "drivers/metal/rendering_context_driver_metal.h"

#include <Block.h>
#include <cstdio>
#include <mach/mach.h>
#include <time.h>

namespace MTL3 {

#pragma mark - Fence

RenderingDeviceDriverMetal::Fence::Fence() :
		group(dispatch_group_create()) {
	completed_handler = Block_copy(^(MTL::CommandBuffer *) {
		completed.increment();
		dispatch_group_leave(group);
	});
}

RenderingDeviceDriverMetal::Fence::~Fence() {
	Block_release(completed_handler);
	dispatch_release(group);
}

void RenderingDeviceDriverMetal::Fence::track(MTL::CommandBuffer *p_command) {
	dispatch_group_enter(group);
	p_command->addCompletedHandler(completed_handler);
}

void RenderingDeviceDriverMetal::Fence::signal(MDCommandBuffer *p_commands) {
	DEV_ASSERT(dispatch_group_wait(group, DISPATCH_TIME_NOW) == 0);
	for (const auto &segment : p_commands->get_trace_segments()) {
		track(segment.get());
	}
	track(p_commands->get_command_buffer());
}

Error RenderingDeviceDriverMetal::Fence::wait() {
	constexpr uint32_t timeout_ms = 2000;
	// A single frame may include several expensive ray segments. Report
	// progress separately from a full interval with no completions.
	uint32_t observed = completed.get();
	while (dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, int64_t(timeout_ms) * NSEC_PER_MSEC)) != 0) {
		const uint32_t current = completed.get();
		if (current != observed) {
#ifdef DEBUG_ENABLED
			print_line(vformat("Metal frame pending after %d ms, %d command buffers completed during poll.", timeout_ms, current - observed));
#endif
			observed = current;
			continue;
		}
#ifdef DEBUG_ENABLED
		ERR_PRINT("timeout waiting for fence");
#else
		print_verbose("timeout waiting for fence");
#endif
	}
	return OK;
}

#pragma mark - Constructor / Destructor

RenderingDeviceDriverMetal::RenderingDeviceDriverMetal(RenderingContextDriverMetal *p_context_driver) :
		::RenderingDeviceDriverMetal(p_context_driver) {
	error_handler = Block_copy(^(MTL::CommandBuffer *p_cb) {
		if (NS::Error *error = p_cb->error()) {
			ERR_PRINT(vformat("Metal command buffer failed (code %d): %s", (int64_t)error->code(), error->localizedDescription()->utf8String()));
		}
	});
}

RenderingDeviceDriverMetal::~RenderingDeviceDriverMetal() {
	Block_release(error_handler);
	for (MDCommandBuffer *cb : command_buffers) {
		memdelete(cb);
	}
}

#pragma mark - Initialization

Error RenderingDeviceDriverMetal::_create_device() {
	Error err = ::RenderingDeviceDriverMetal::_create_device();
	ERR_FAIL_COND_V(err, err);

	device_queue = NS::TransferPtr(device->newCommandQueue());
	ERR_FAIL_NULL_V(device_queue.get(), ERR_CANT_CREATE);
	device_queue->setLabel(MTLSTR("Godot Main Command Queue"));

	return OK;
}

void RenderingDeviceDriverMetal::_resolve_sync_mode() {
	if (sync_mode == Barriers) {
		print_verbose("Metal 3: Barrier synchronization enabled.");
		base_hazard_tracking = MTL::ResourceHazardTrackingModeUntracked;
		// Apple GPUs only sample counters at stage boundaries, which is all the
		// timestamp encoders rely on.
		timestamp_queries_supported = device->supportsCounterSampling(MTL::CounterSamplingPointAtStageBoundary);
		if (timestamp_queries_supported) {
			timestamp_fence = NS::TransferPtr(device->newFence());
		}
	} else {
		print_verbose("Metal 3: Native hazard tracking enabled.");
	}
}

Error RenderingDeviceDriverMetal::initialize(uint32_t p_device_index, uint32_t p_frame_count) {
	Error err = _initialize(p_device_index, p_frame_count);
	ERR_FAIL_COND_V(err, err);

	return OK;
}

#pragma mark - Residency

void RenderingDeviceDriverMetal::add_residency_set_to_main_queue(MTL::ResidencySet *p_set) {
	if (p_set) {
		device_queue->addResidencySet(p_set);
	}
}

void RenderingDeviceDriverMetal::remove_residency_set_to_main_queue(MTL::ResidencySet *p_set) {
	if (p_set) {
		device_queue->removeResidencySet(p_set);
	}
}

#pragma mark - Fences

RDD::FenceID RenderingDeviceDriverMetal::fence_create() {
	return FenceID(memnew(Fence));
}

Error RenderingDeviceDriverMetal::fence_wait(FenceID p_fence) {
	Fence *fence = (Fence *)(p_fence.id);
	return fence->wait();
}

void RenderingDeviceDriverMetal::fence_free(FenceID p_fence) {
	Fence *fence = (Fence *)(p_fence.id);
	memdelete(fence);
}

#pragma mark - Semaphores

RDD::SemaphoreID RenderingDeviceDriverMetal::semaphore_create() {
	if (sync_mode != HazardTracking) {
		Semaphore *sem = memnew(Semaphore(NS::TransferPtr(device->newEvent())));
		return SemaphoreID(sem);
	}
	return SemaphoreID(1);
}

void RenderingDeviceDriverMetal::semaphore_free(SemaphoreID p_semaphore) {
	if (sync_mode != HazardTracking) {
		Semaphore *sem = (Semaphore *)(p_semaphore.id);
		memdelete(sem);
	}
}

#pragma mark - Command Queues

RDD::CommandQueueID RenderingDeviceDriverMetal::command_queue_create(CommandQueueFamilyID p_cmd_queue_family, bool p_identify_as_main_queue) {
	return CommandQueueID(1);
}

// CPU task page-ins include other threads and file mappings. They do not
// count GPU faults. Only sample them when submission diagnostics are enabled.
static int64_t trace_pageins() {
	task_events_info_data_t events = {};
	mach_msg_type_number_t count = TASK_EVENTS_INFO_COUNT;
	if (task_info(mach_task_self(), TASK_EVENTS_INFO, reinterpret_cast<task_info_t>(&events), &count) != KERN_SUCCESS) {
		return -1;
	}
	return uint32_t(events.pageins);
}

void RenderingDeviceDriverMetal::command_begin_raytracing_pass(CommandBufferID p_cmd_buffer) {
	MDCommandBuffer *commands = (MDCommandBuffer *)p_cmd_buffer.id;
	commands->begin_raytracing_pass();
}

void RenderingDeviceDriverMetal::command_buffer_prepare_for_swap_chain(CommandBufferID p_cmd_buffer) {
	MDCommandBuffer *commands = (MDCommandBuffer *)p_cmd_buffer.id;
	const auto &segments = commands->get_trace_segments();
	if (sync_mode != HazardTracking || segments.size() <= TRACE_SUBMISSION_WINDOW + uint32_t(commands->has_build_segment())) {
		return;
	}

	// The screen pass acquires its drawable while recording. Behind a long
	// trace it can expire before presentation, and the screen fence sees
	// none of the earlier command buffers completing. Native tracking
	// orders main queue work without any pending semaphore waits.
#ifdef DEBUG_ENABLED
	static const bool reported = []() {
		print_verbose("METAL_RT_PREPRESENT=active");
		return true;
	}();
	(void)reported;
#endif
	static const bool profile = OS::get_singleton()->get_environment("GODOT_MTL_RT_SUBMISSION_TIMES") == "1";
	const int64_t pageins_before = profile ? trace_pageins() : -1;
	const uint64_t begin = profile ? OS::get_singleton()->get_ticks_usec() : 0;
	// Mirror end_segment() before the early submission. Internal uploads
	// use a separate queue and must be visible to the trace first.
	{
		MutexLock lock(copy_queue_mutex);
		_copy_queue_flush();
	}
	_bda_commit_residency();
	const Span<NS::SharedPtr<MTL::CommandBuffer>> prefix(segments.ptr(), segments.size() - 1);
	Fence progress;
	for (const auto &segment : prefix) {
		progress.track(segment.get());
	}
	const uint64_t prepared = profile ? OS::get_singleton()->get_ticks_usec() : 0;
	// Metal reports GPUStartTime and GPUEndTime on the host uptime clock.
	const uint64_t submit_begin_ns = profile ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
	_submit_trace_segments(prefix);
	const uint64_t submitted_ns = profile ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
	progress.wait();
	if (profile) {
		// The existing fence makes all prefix timestamps available here.
		// Do not add completion handlers or serialize the trailing strip.
		const uint64_t wait_end_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		const int64_t pageins_after = trace_pageins();
		const int64_t pageins = pageins_before >= 0 && pageins_after >= pageins_before ? pageins_after - pageins_before : -1;
		String intervals;
		for (const auto &segment : prefix) {
			intervals += " " + String::num_uint64(uint64_t(segment->GPUStartTime() * 1e9)) + "-" + String::num_uint64(uint64_t(segment->GPUEndTime() * 1e9));
		}
		if (commands->get_blas_builds()) {
			std::fprintf(stderr, "METAL_RT_BUILD start_us=%llu builds=%u separate=%u allocated=%llu recommended=%llu\n",
					(unsigned long long)begin, commands->get_blas_builds(), (unsigned)commands->has_build_segment(),
					(unsigned long long)device->currentAllocatedSize(), (unsigned long long)device->recommendedMaxWorkingSetSize());
		}
		std::fprintf(stderr, "METAL_RT_SUBMISSION start_us=%llu prepare_us=%llu submit_us=%llu wait_us=%llu strips=%u gpu_ns=%s host_ns=%llu-%llu pageins=%lld\n",
				(unsigned long long)begin, (unsigned long long)(prepared - begin), (unsigned long long)((submitted_ns - submit_begin_ns) / 1000),
				(unsigned long long)((wait_end_ns - submitted_ns) / 1000), (unsigned)prefix.size(), intervals.utf8().get_data(),
				(unsigned long long)submit_begin_ns, (unsigned long long)wait_end_ns, (long long)pageins);
	}
	// Leave the last strip and the trailing commands in the normal chain.
	commands->retain_last_trace_segment();
}

void RenderingDeviceDriverMetal::_submit_trace_segments(Span<NS::SharedPtr<MTL::CommandBuffer>> p_segments) {
	// Reserve queue order before committing the trailing command buffer.
	// Only keep a bounded window of strips executing at a time.
	for (uint32_t i = 0; i < p_segments.size(); i++) {
		const auto &segment = p_segments[i];
		segment->addCompletedHandler(error_handler);
		segment->enqueue();
		if (i >= TRACE_SUBMISSION_WINDOW) {
			// Retain only the next buffer. Even a failed predecessor must
			// drain the queue, otherwise the frame fence can never signal.
			p_segments[i - TRACE_SUBMISSION_WINDOW]->addCompletedHandler([next = segment](MTL::CommandBuffer *) {
				next->commit();
			});
		}
	}
	for (uint32_t i = 0; i < TRACE_SUBMISSION_WINDOW && i < p_segments.size(); i++) {
		p_segments[i]->commit();
	}
}

void RenderingDeviceDriverMetal::_commit(MDCommandBuffer *p_cmd_buffer) {
	const auto &segments = p_cmd_buffer->get_trace_segments();
	// A pre-presentation wait ends before the last strip and screen pass.
	// Correlate their GPU spans with the next prefix on the same uptime
	// clock. Only install callbacks when explicitly profiling the tail.
	static const bool profile_tail = OS::get_singleton()->get_environment("GODOT_MTL_RT_TAIL_TIMES") == "1";
	if (profile_tail && segments.size() == 1 && !p_cmd_buffer->has_build_segment()) {
		const uint64_t stamp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		auto record = [stamp](MTL::CommandBuffer *p_buffer, const char *p_kind) {
			p_buffer->addCompletedHandler([stamp, p_kind](MTL::CommandBuffer *p_completed) {
				std::fprintf(stderr, "METAL_RT_TAIL commit_ns=%llu kind=%s gpu_ns=%llu-%llu\n",
						(unsigned long long)stamp, p_kind, (unsigned long long)(p_completed->GPUStartTime() * 1e9),
						(unsigned long long)(p_completed->GPUEndTime() * 1e9));
			});
		};
		record(segments[0].get(), "strip");
		if (MTL::CommandBuffer *trailing = p_cmd_buffer->get_command_buffer()) {
			record(trailing, "trailing");
		}
	}
	_submit_trace_segments(segments);
	if (MTL::CommandBuffer *cb = p_cmd_buffer->get_command_buffer()) {
		cb->addCompletedHandler(error_handler);
	}
	p_cmd_buffer->commit();
}

void RenderingDeviceDriverMetal::_submit(VectorView<SemaphoreID> p_wait_sem, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_sem, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) {
	const uint32_t size = p_cmd_buffers.size();
	if (size == 0) {
		return;
	}

	// Only the explicit barrier path owns semaphore events. Both modes
	// must attach the fence and present on the same final command buffer.
	const bool use_events = sync_mode != HazardTracking;
	if (use_events && p_wait_sem.size() > 0) {
		MTL::CommandBuffer *cb = device_queue->commandBuffer();
#ifdef DEV_ENABLED
		cb->setLabel(MTLSTR("Wait Command Buffer"));
#endif
		for (uint32_t i = 0; i < p_wait_sem.size(); i++) {
			Semaphore *sem = (Semaphore *)p_wait_sem[i].id;
			cb->encodeWait(sem->event.get(), sem->value);
		}
		cb->commit();
	}

	for (uint32_t i = 0; i < size - 1; i++) {
		_commit((MDCommandBuffer *)(p_cmd_buffers[i].id));
	}

	// Attach the frame fence before submitting the final buffer and its trace segments.
	MDCommandBuffer *cmd_buffer = (MDCommandBuffer *)(p_cmd_buffers[size - 1].id);
	Fence *fence = (Fence *)(p_cmd_fence.id);
	if (fence != nullptr) {
		cmd_buffer->end();
		fence->signal(cmd_buffer);
	}

	for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
		SwapChain *swap_chain = (SwapChain *)(p_swap_chains[i].id);
		RenderingContextDriverMetal::Surface *metal_surface = (RenderingContextDriverMetal::Surface *)(swap_chain->surface);
		metal_surface->present(cmd_buffer);
	}

	_commit(cmd_buffer);

	if (use_events && p_cmd_sem.size() > 0) {
		MTL::CommandBuffer *cb = device_queue->commandBuffer();
		for (uint32_t i = 0; i < p_cmd_sem.size(); i++) {
			Semaphore *sem = (Semaphore *)p_cmd_sem[i].id;
			sem->value++;
			cb->encodeSignalEvent(sem->event.get(), sem->value);
		}
		cb->commit();
	}
}

Error RenderingDeviceDriverMetal::command_queue_execute_and_present(CommandQueueID p_cmd_queue, VectorView<SemaphoreID> p_wait_sem, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_sem, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) {
	_bda_commit_residency();
	_submit(p_wait_sem, p_cmd_buffers, p_cmd_sem, p_cmd_fence, p_swap_chains);

	if (p_swap_chains.size() > 0) {
		// Used as a signal that we're presenting, so this is the end of a frame.
		MTL::CaptureScope *scope = device_scope.get();
		scope->endScope();
		scope->beginScope();
	}

	return OK;
}

void RenderingDeviceDriverMetal::command_queue_free(CommandQueueID p_cmd_queue) {
}

#pragma mark - Command Pools

RDD::CommandPoolID RenderingDeviceDriverMetal::command_pool_create(CommandQueueFamilyID p_cmd_queue_family, CommandBufferType p_cmd_buffer_type) {
	DEV_ASSERT(p_cmd_buffer_type == COMMAND_BUFFER_TYPE_PRIMARY);
	// There is one queue, so the pool only records the family.
	return CommandPoolID(p_cmd_queue_family.id);
}

bool RenderingDeviceDriverMetal::command_pool_reset(CommandPoolID p_cmd_pool) {
	return true;
}

void RenderingDeviceDriverMetal::command_pool_free(CommandPoolID p_cmd_pool) {
	// Nothing to free - the device_queue is managed by SharedPtr.
}

#pragma mark - Timestamp

RDD::QueryPoolID RenderingDeviceDriverMetal::timestamp_query_pool_create(uint32_t p_query_count) {
	if (timestamp_queries_supported) {
		QueryPool *pool = QueryPool::create(device, p_query_count);
		if (pool != nullptr) {
			return QueryPoolID(pool);
		}
		WARN_PRINT_ONCE("Metal 3: The device does not expose the timestamp counter set; GPU timestamps are unavailable.");
		timestamp_queries_supported = false;
	}
	return ::RenderingDeviceDriverMetal::timestamp_query_pool_create(p_query_count);
}

void RenderingDeviceDriverMetal::timestamp_query_pool_free(QueryPoolID p_pool_id) {
	if (!timestamp_queries_supported) {
		return ::RenderingDeviceDriverMetal::timestamp_query_pool_free(p_pool_id);
	}
	QueryPool *pool = (QueryPool *)(p_pool_id.id);
	memdelete(pool);
}

void RenderingDeviceDriverMetal::timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	if (!timestamp_queries_supported) {
		return ::RenderingDeviceDriverMetal::timestamp_query_pool_get_results(p_pool_id, p_query_count, r_results);
	}
	QueryPool *pool = (QueryPool *)(p_pool_id.id);
	pool->get_results(p_query_count, r_results);
}

uint64_t RenderingDeviceDriverMetal::timestamp_query_result_to_time(uint64_t p_result) {
	return p_result; // Already converted to nanoseconds in get_results.
}

void RenderingDeviceDriverMetal::command_timestamp_write(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_index) {
	if (!timestamp_queries_supported) {
		return ::RenderingDeviceDriverMetal::command_timestamp_write(p_cmd_buffer, p_pool_id, p_index);
	}
	MDCommandBuffer *cmd = (MDCommandBuffer *)(p_cmd_buffer.id);
	QueryPool *pool = (QueryPool *)(p_pool_id.id);
	cmd->timestamp_write(pool, p_index, timestamp_fence.get());
}

#pragma mark - Command Buffers

RDD::CommandBufferID RenderingDeviceDriverMetal::command_buffer_create(CommandPoolID p_cmd_pool) {
	// Transfer workers record concurrently and are ordered by semaphores, so they use no level fences.
	bool use_level_fences = sync_mode != HazardTracking && p_cmd_pool.id == COMMAND_QUEUE_FAMILY_GRAPHICS_BIT;
	MDLevelFences *level_fences = use_level_fences ? &main_level_fences : nullptr;
	MDCommandBuffer *obj = memnew(MDCommandBuffer(device_queue.get(), this, level_fences));
	command_buffers.push_back(obj);
	return CommandBufferID(obj);
}

} // namespace MTL3
