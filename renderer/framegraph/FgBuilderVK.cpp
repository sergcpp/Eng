#include "FgBuilder.h"

#include <string_view>

#include <Ren/Config.h>
#include <Ren/Context.h>
#include <Ren/DebugMarker.h>
#include <Ren/DrawCall.h>
#include <Ren/Vk/VKCtx.h>
#include <Sys/ScopeExit.h>

#include "FgNode.h"

namespace Ren {
VkBufferUsageFlags GetVkBufferUsageFlags(const ApiContext &api, eBufType type);
VkMemoryPropertyFlags GetVkMemoryPropertyFlags(eBufType type);
uint32_t FindMemoryType(uint32_t search_from, const VkPhysicalDeviceMemoryProperties *mem_properties,
                        uint32_t mem_type_bits, VkMemoryPropertyFlags desired_mem_flags, VkDeviceSize desired_size);
VkImageUsageFlags to_vk_image_usage(Bitmask<eImgUsage> usage, eFormat format);
} // namespace Ren

namespace FgBuilderInternal {
extern const bool EnableResourceAliasing;

void insert_sorted(Ren::SmallVectorImpl<Eng::FgResHandle> &vec, const Eng::FgResHandle val) {
    const auto it = std::lower_bound(std::begin(vec), std::end(vec), val);
    if (it == std::end(vec) || val < (*it)) {
        vec.insert(it, val);
    }
}
} // namespace FgBuilderInternal

// Resets the per-frame Viewer-coordination flags and runs the overlap path when the graph has
// async nodes that fit the fixed job rings; false => caller falls through to the batch loop.
bool Eng::FgBuilder::TryExecuteJobs() {
    Ren::ApiContext &api = ctx_.api();
    api.framegraph_job_mode = false;
    job_execute_ = false;
    api.job_ui_wait_count = 0;
    api.job_ui_signal_count = 0;

    if (async_nodes_.empty()) {
        overlap_path_active_ = false;
        return false;
    }
    // Job-mode submit discipline (UI-cb open hook, backbuffer-job waits) is app-integration: harnesses
    // that begin draw_cmd_buf manually stay on the batch path.
    if (!api.ui_cb_begin_fn) {
        overlap_path_active_ = false;
        return false;
    }
    // Overlap requires draw_cmd_buf still closed here: an early open baselines its layouts
    // before the job buffers' transitions exist. Such frames fall back to the batch path.
    if (api.draw_cb_open) {
        if (overlap_path_active_) {
            overlap_path_active_ = false;
            ctx_.log()->Warning("FgBuilder: overlap path paused - draw command buffer was opened before the framegraph");
        } else if (!overlap_bail_logged_) {
            overlap_bail_logged_ = true;
            ctx_.log()->Warning(
                "FgBuilder: %d async job(s) scheduled, but the draw command buffer was already opened by a "
                "pre-framegraph recorder (texture/scene uploads) - running batch",
                int(jobs_.size()));
        }
        return false;
    }
    // An incomplete topological order means the constraint graph has a cycle (unschedulable);
    // fall back to the single-graphics path rather than under-submit jobs.
    if (job_order_.size() != jobs_.size()) {
        if (!overlap_bail_logged_) {
            overlap_bail_logged_ = true;
            ctx_.log()->Warning("FgBuilder: job graph has a scheduling cycle - running on graphics");
        }
        return false;
    }

    int per_queue[3] = {0, 0, 0};
    for (const FgJob &job : jobs_) {
        ++per_queue[int(job.queue)];
    }
    // Need >=1 graphics job: the last one is the backbuffer writer, recorded into draw_cmd_buf
    // alongside the UI (which carries the swapchain acquire wait + leading barrier).
    bool jobs_fit = per_queue[0] >= 1 && per_queue[0] <= Ren::ApiContext::MaxJobsPerQueue &&
                    per_queue[1] <= Ren::ApiContext::MaxJobsPerQueue &&
                    per_queue[2] <= Ren::ApiContext::MaxJobsPerQueue &&
                    int(job_edges_.size()) <= Ren::ApiContext::MaxJobEdges;
    // A device without a dedicated family has no queue (or job command buffers) for it.
    if (per_queue[1] > 0 && !api.compute_queue) {
        jobs_fit = false;
    }
    if (per_queue[2] > 0 && !api.transfer_queue) {
        jobs_fit = false;
    }
    if (!jobs_fit) {
        if (!overlap_bail_logged_) {
            overlap_bail_logged_ = true;
            ctx_.log()->Warning("FgBuilder: job graph not schedulable on available queues - running on graphics");
        }
        return false;
    }

    if (!overlap_path_active_) {
        overlap_path_active_ = true;
        overlap_bail_logged_ = false;
        ctx_.log()->Info("FgBuilder: overlap path active (jobs submitted on dedicated queues)");
    }
    ExecuteJobs();
    return true;
}

// Overlap execution: each job records into its queue's ring cb, submitted in topological order,
// cross-queue deps as per-edge binary semaphores; only the backbuffer job + UI touch the swapchain.
void Eng::FgBuilder::OpenUiCmdBuf() {
    Ren::ApiContext &api = ctx_.api();
    if (api.draw_cb_open || !api.ui_cb_begin_fn) {
        return;
    }
    api.ui_cb_begin_fn(api.ui_cb_begin_user);
}

void Eng::FgBuilder::ExecuteJobs() {
    Ren::ApiContext &api = ctx_.api();
    const int bfe = ctx_.backend_frame();

    api.framegraph_job_mode = true;
    job_execute_ = true;
    api.job_ui_wait_count = 0;
    api.job_ui_signal_count = 0;
    node_timings_[bfe].clear();

    // Rebuild boundary: old-graph submits never signaled the new readiness semaphores - graphics
    // idle suffices because every scheduled job chains into the backbuffer job through edges.
    if (async_fresh_graph_) {
        api.vkQueueWaitIdle(api.graphics_queue);
        async_fresh_graph_ = false;
    }

    // The last job of each async queue carries that queue's slot-reuse fence; the last graphics
    // job writes the backbuffer and is recorded into draw_cmd_buf (the UI submit).
    int last_compute_job = -1, last_transfer_job = -1, bb_job = -1;
    for (const int j : job_order_) {
        if (jobs_[j].queue == eFgQueueType::Compute) {
            last_compute_job = j;
        } else if (jobs_[j].queue == eFgQueueType::Transfer) {
            last_transfer_job = j;
        } else {
            bb_job = j;
        }
    }

    // Query-pool reset must precede every query write across queues: submitted FIRST on graphics
    // (ring + draw cb via same-queue order; compute/transfer wait the sems - see VKCtx.h).
    {
        bool reset_needed[2] = {false, false}; // [0]=compute, [1]=transfer
        for (const FgJob &job : jobs_) {
            if (job.queue == eFgQueueType::Compute) {
                reset_needed[0] = true;
            } else if (job.queue == eFgQueueType::Transfer) {
                reset_needed[1] = true;
            }
        }

        VkCommandBuffer rcb = api.job_reset_cb[bfe];
        const VkResult reset_res = api.vkResetCommandBuffer(rcb, 0);
        assert(reset_res == VK_SUCCESS);
        VkCommandBufferBeginInfo begin_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        const VkResult begin_res = api.vkBeginCommandBuffer(rcb, &begin_info);
        assert(begin_res == VK_SUCCESS);
        api.vkCmdResetQueryPool(rcb, api.query_pools[bfe], 0, Ren::MaxTimestampQueries);
        const VkResult end_res = api.vkEndCommandBuffer(rcb);
        assert(end_res == VK_SUCCESS);
        VkSemaphore reset_sems[2];
        uint32_t reset_sig_count = 0;
        for (int s = 0; s < 2; ++s) {
            if (reset_needed[s]) {
                reset_sems[reset_sig_count++] = api.job_reset_sem[bfe][s];
            }
        }
        api.SubmitOnQueue(api.graphics_queue, rcb, Ren::Span<const VkSemaphore>{},
                          Ren::Span<const VkSemaphore>(reset_sems, reset_sig_count), nullptr);
    }

    // Barriers per node, not per job (a job can contain dependent nodes; one job-wide barrier would
    // collapse their intermediate layouts). Timestamp policy mirrors the batch path.
    const bool detailed_ts = ctx_.validation_level() > 0 || detailed_timestamps_;
    auto record_nodes = [&](const FgJob &job, VkCommandBuffer cb, const int q) {
        const bool src_none = q != 0;
        Ren::Bitmask<Ren::eStage> queue_stages(Ren::eStage::Transfer);
        if (q == 1) {
            // Compute queues execute RT commands too (SWRT, AS builds); clipping RT stages out
            // empties the mask and leaves AS access bits on BOTTOM_OF_PIPE (VUID-dstAccessMask).
            queue_stages |= Ren::Bitmask<Ren::eStage>(Ren::eStage::ComputeShader) | Ren::eStage::RayTracingShader |
                            Ren::eStage::AccStructureBuild;
        }
        for (FgNode *cur_node : job.nodes) {
            {
                Ren::SmallVector<Ren::TransitionInfo, 16> res_transitions;
                Ren::Bitmask<Ren::eStage> src_stages, dst_stages;
                Ren::SmallVector<const void *, 16> seen;
                for (const FgResource &res : cur_node->input_) {
                    HandleResourceTransition(res, res_transitions, src_stages, dst_stages, seen, src_none);
                }
                for (const FgResource &res : cur_node->output_) {
                    HandleResourceTransition(res, res_transitions, src_stages, dst_stages, seen, src_none);
                }
                if (src_none) {
                    src_stages &= queue_stages;
                    dst_stages &= queue_stages;
                }
                Ren::TransitionResourceStates(api, ctx_.storages(), cb, src_stages, dst_stages, res_transitions);
            }
            Ren::DebugMarker _(api, cb, cur_node->name());

            node_timing_t &node_interval = node_timings_[bfe].emplace_back();
            node_interval.name = cur_node->name();
            node_interval.node = cur_node;
            if (detailed_ts) {
                node_interval.query_beg = ctx_.WriteTimestamp(true);
            }

            cur_node->Execute(*this);

            if (detailed_ts) {
                node_interval.query_end = ctx_.WriteTimestamp(false);
            }
        }
    };

    int job_slot[3] = {0, 0, 0};
    // Recorded into the UI command buffer, which is opened (and thus layout-baselined) only when the
    // backbuffer job below starts recording.
    const Ren::CommandBuffer saved_cmd_buf = api.draw_cmd_buf[ctx_.backend_frame()];

    // No external recorder may lazy-open draw_cmd_buf while a ring buffer is current
    api.job_recording = true;

    for (const int j : job_order_) {
        const FgJob &job = jobs_[j];
        const int q = int(job.queue);

        if (j == bb_job) {
            continue; // Recorded (and thus tracked) last: it is submitted last, with the UI.
        }

        VkQueue queue = q == 0 ? api.graphics_queue : q == 1 ? api.compute_queue : api.transfer_queue;
        const bool first_of_queue = job_slot[q] == 0;
        VkCommandBuffer cb = api.job_cmd_buf[q][bfe][job_slot[q]++];

        const VkResult reset_res = api.vkResetCommandBuffer(cb, 0);
        assert(reset_res == VK_SUCCESS);
        VkCommandBufferBeginInfo begin_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        const VkResult begin_res = api.vkBeginCommandBuffer(cb, &begin_info);
        assert(begin_res == VK_SUCCESS);

        api.curr_cmd_buf = cb;
        record_nodes(job, cb, q);
        api.curr_cmd_buf = {};

        const VkResult end_res = api.vkEndCommandBuffer(cb);
        assert(end_res == VK_SUCCESS);

        // Waits/signals: this job's cross-queue edges only (the acquire wait lives in the UI
        // submit). Each edge is signaled once and waited once per frame.
        VkSemaphore wait_sems[Ren::ApiContext::MaxJobEdges + 1];
        VkSemaphore signal_sems[Ren::ApiContext::MaxJobEdges];
        uint32_t wait_count = 0, signal_count = 0;
        for (const int e : job.waits) {
            wait_sems[wait_count++] = api.job_semaphores[e][bfe];
        }
        if (q != 0 && first_of_queue) {
            wait_sems[wait_count++] = api.job_reset_sem[bfe][q - 1];
        }
        for (const int e : job.signals) {
            signal_sems[signal_count++] = api.job_semaphores[e][bfe];
        }

        VkFence fence = {};
        if (j == last_compute_job) {
            fence = api.compute_fence[bfe];
            api.compute_fence_pending[bfe] = true;
        } else if (j == last_transfer_job) {
            fence = api.transfer_fence[bfe];
            api.transfer_fence_pending[bfe] = true;
        }

        api.SubmitOnQueue(queue, cb, Ren::Span<const VkSemaphore>(wait_sems, wait_count),
                          Ren::Span<const VkSemaphore>(signal_sems, signal_count), fence);
    }

    // The backbuffer job is submitted last (with the UI, in draw_cmd_buf), so its transitions are
    // tracked last too: the layout tracker must advance in submission order, not topological order.
    if (bb_job != -1) {
        const FgJob &job = jobs_[bb_job];
        api.job_ui_wait_count = 0;
        api.job_ui_signal_count = 0;
        for (const int e : job.waits) {
            api.job_ui_wait_sems[api.job_ui_wait_count++] = api.job_semaphores[e][bfe];
        }
        for (const int e : job.signals) {
            api.job_ui_signal_sems[api.job_ui_signal_count++] = api.job_semaphores[e][bfe];
        }
        if (api.ui_cb_begin_fn) {
            api.ui_cb_begin_fn(api.ui_cb_begin_user); // begin draw_cmd_buf: layout baseline = submission order
        }
        api.curr_cmd_buf = saved_cmd_buf;
        record_nodes(job, saved_cmd_buf, int(job.queue));
    }

    api.job_recording = false;
    api.curr_cmd_buf = api.draw_cb_open ? saved_cmd_buf : Ren::CommandBuffer{};

    // Final entry mirrors the batch path's "GRAPH TOTAL" (the UI table skips the last entry); in
    // job mode it brackets the UI submit's cb, the only buffer spanning the frame's tail.
    node_timing_t &total_interval = node_timings_[bfe].emplace_back();
    total_interval.name = "GRAPH TOTAL";
    total_interval.query_beg = api.gpu_start_query;
    total_interval.query_end =
        (api.draw_cb_open && api.gpu_start_query >= 0) ? ctx_.WriteTimestamp(false) : total_interval.query_beg;
}

bool Eng::FgBuilder::AllocateNeededResources_MemHeaps() {
    using namespace FgBuilderInternal;

    struct resource_t {
        eFgResType type;
        uint8_t mem_heap = 0xff;
        uint16_t index;
        uint16_t lifetime[2][2];
        uint32_t mem_offset = 0xffffffff;
        uint32_t mem_size = 0;
        uint32_t mem_alignment = 0;

        std::variant<std::monostate, Ren::BufferMain, Ren::ImageMain> main;
    };

    const Ren::ApiContext &api = ctx_.api();
    const Ren::StoragesRef &storages = ctx_.storages();

    std::vector<resource_t> all_resources;
    std::vector<int> resources_by_memory_type[32];
    std::vector<int> buffer_to_resource(name_to_buffer_.capacity(), -1);
    std::vector<int> image_to_resource(name_to_image_.capacity(), -1);

    // Failure-path cleanup only: on success `all_resources` is cleared before this runs (end of
    // function), so the loop sees an empty vector. Do not move the clear after the return.
    SCOPE_EXIT({
        for (resource_t &res : all_resources) {
            if (std::holds_alternative<std::monostate>(res.main)) {
                continue;
            }
            if (res.type == eFgResType::Buffer) {
                api.vkDestroyBuffer(api.device, std::get<Ren::BufferMain>(res.main).buf, nullptr);
            } else if (res.type == eFgResType::Image) {
                api.vkDestroyImage(api.device, std::get<Ren::ImageMain>(res.main).img, nullptr);
            }
        }
    });

    //
    // Gather resources info
    //
    for (auto it = std::begin(name_to_buffer_); it != std::end(name_to_buffer_); ++it) {
        const auto &[fgbuf_main, fgbuf_cold] = buffers_.GetUnsafe(it->val);
        if (fgbuf_cold.external || !fgbuf_cold.lifetime.is_used()) {
            continue;
        }
        if (fgbuf_cold.desc.type == Ren::eBufType::Upload || fgbuf_cold.desc.type == Ren::eBufType::Readback) {
            // Upload/Readback buffers will use dedicated allocation
            continue;
        }

        resource_t &new_res = all_resources.emplace_back();
        new_res.type = eFgResType::Buffer;
        new_res.index = uint16_t(it.index());
        if (EnableResourceAliasing) {
            GetResourceFrameLifetime(fgbuf_cold, new_res.lifetime);
        } else {
            new_res.lifetime[0][0] = new_res.lifetime[1][0] = 0;
            new_res.lifetime[0][1] = new_res.lifetime[1][1] = uint16_t(reordered_nodes_.size());
        }

        VkBufferCreateInfo buf_create_info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buf_create_info.size = VkDeviceSize(fgbuf_cold.desc.size);
        buf_create_info.usage = GetVkBufferUsageFlags(api, fgbuf_cold.desc.type);
        buf_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (std::find(begin(cross_queue_buffers_), end(cross_queue_buffers_), it->val) != end(cross_queue_buffers_) &&
            api.concurrent_families.size() > 1) {
            buf_create_info.sharingMode = VK_SHARING_MODE_CONCURRENT;
            buf_create_info.queueFamilyIndexCount = uint32_t(api.concurrent_families.size());
            buf_create_info.pQueueFamilyIndices = api.concurrent_families.data();
        }

        Ren::BufferMain new_buf = {};
        VkResult res = api.vkCreateBuffer(api.device, &buf_create_info, nullptr, &new_buf.buf);
        if (res != VK_SUCCESS) {
            ctx_.log()->Error("Failed to create buffer %s!", fgbuf_cold.name.c_str());
            return false;
        }

#ifdef REN_ENABLE_GPU_DEBUG
        VkDebugUtilsObjectNameInfoEXT name_info = {VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
        name_info.objectType = VK_OBJECT_TYPE_BUFFER;
        name_info.objectHandle = uint64_t(new_buf.buf);
        name_info.pObjectName = fgbuf_cold.name.c_str();
        api.vkSetDebugUtilsObjectNameEXT(api.device, &name_info);
#endif

        VkMemoryRequirements memory_requirements = {};
        api.vkGetBufferMemoryRequirements(api.device, new_buf.buf, &memory_requirements);

        const VkMemoryPropertyFlags memory_props = Ren::GetVkMemoryPropertyFlags(fgbuf_cold.desc.type);

        const uint32_t memory_type = Ren::FindMemoryType(0, &api.mem_properties, memory_requirements.memoryTypeBits,
                                                         memory_props, memory_requirements.size);
        assert(memory_type < 32);

        new_res.mem_size = uint32_t(memory_requirements.size);
        new_res.mem_alignment = uint32_t(memory_requirements.alignment);
        if (fgbuf_cold.desc.type == Ren::eBufType::Storage && api.raytracing_supported) {
            // Account for the usage as scratch buffer for acceleration structures
            new_res.mem_alignment =
                std::max(new_res.mem_alignment, api.acc_props.minAccelerationStructureScratchOffsetAlignment);
        }
        new_res.main = new_buf;
        resources_by_memory_type[memory_type].push_back(int(all_resources.size()) - 1);
        buffer_to_resource[it->val] = int(all_resources.size()) - 1;
    }

    for (auto it = std::begin(name_to_image_); it != std::end(name_to_image_); ++it) {
        const auto &[fgimg_main, fgimg_cold] = images_.GetUnsafe(it->val);
        if (fgimg_cold.external || !fgimg_cold.lifetime.is_used()) {
            continue;
        }

        resource_t &new_res = all_resources.emplace_back();
        new_res.type = eFgResType::Image;
        new_res.index = uint16_t(it.index());
        if (EnableResourceAliasing) {
            GetResourceFrameLifetime(fgimg_cold, new_res.lifetime);
        } else {
            // In case of no aliasing lifetime spans for the whole frame
            new_res.lifetime[0][0] = new_res.lifetime[1][0] = 0;
            new_res.lifetime[0][1] = new_res.lifetime[1][1] = uint16_t(reordered_nodes_.size());
        }

        Ren::ImgParams &p = fgimg_cold.desc;
        if (fgimg_cold.history_index != 0xffff) {
            // combine usage flags
            FgAllocImgCold &hist_img = images_.GetUnsafe(fgimg_cold.history_index).second;
            p.usage |= hist_img.desc.usage;
            hist_img.desc.usage = p.usage;
        }
        if (fgimg_cold.history_of != 0xffff) {
            // combine usage flags
            FgAllocImgCold &hist_img = images_.GetUnsafe(fgimg_cold.history_of).second;
            p.usage |= hist_img.desc.usage;
            hist_img.desc.usage = p.usage;
        }

        Ren::ImageMain new_img = {};
        { // create new image
            int mip_count = p.mip_count;
            if (!mip_count) {
                mip_count = Ren::CalcMipCount(p.w, p.h, 1);
            }

            VkImageCreateInfo img_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            img_info.imageType =
                (p.flags & Ren::eImgFlags::Array) ? VK_IMAGE_TYPE_2D : (p.d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D);
            img_info.extent.width = uint32_t(p.w);
            img_info.extent.height = uint32_t(p.h);
            img_info.extent.depth = (p.flags & Ren::eImgFlags::Array) ? 1 : std::max<uint32_t>(p.d, 1);
            img_info.mipLevels = mip_count;
            img_info.arrayLayers = (p.flags & Ren::eImgFlags::Array) ? std::max<uint32_t>(p.d, 1) : 1;
            img_info.format = Ren::VKFormatFromFormat(p.format);
            img_info.tiling = VK_IMAGE_TILING_OPTIMAL;
            img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            assert(uint8_t(p.usage) != 0);
            img_info.usage = Ren::to_vk_image_usage(p.usage, p.format);

            img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            if (std::find(begin(cross_queue_images_), end(cross_queue_images_), it->val) != end(cross_queue_images_) &&
                api.concurrent_families.size() > 1) {
                img_info.sharingMode = VK_SHARING_MODE_CONCURRENT;
                img_info.queueFamilyIndexCount = uint32_t(api.concurrent_families.size());
                img_info.pQueueFamilyIndices = api.concurrent_families.data();
            }
            img_info.samples = VkSampleCountFlagBits(p.samples);
            img_info.flags = 0;

            const VkResult res = api.vkCreateImage(api.device, &img_info, nullptr, &new_img.img);
            if (res != VK_SUCCESS) {
                ctx_.log()->Error("Failed to create image %s!", fgimg_cold.name.c_str());
                return false;
            }

#ifdef REN_ENABLE_GPU_DEBUG
            VkDebugUtilsObjectNameInfoEXT name_info = {VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
            name_info.objectType = VK_OBJECT_TYPE_IMAGE;
            name_info.objectHandle = uint64_t(new_img.img);
            name_info.pObjectName = fgimg_cold.name.c_str();
            api.vkSetDebugUtilsObjectNameEXT(api.device, &name_info);
#endif
        }

        VkMemoryRequirements memory_requirements;
        api.vkGetImageMemoryRequirements(api.device, new_img.img, &memory_requirements);

        VkMemoryPropertyFlags memory_props = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        const uint32_t memory_type = Ren::FindMemoryType(0, &api.mem_properties, memory_requirements.memoryTypeBits,
                                                         memory_props, memory_requirements.size);
        assert(memory_type < 32);

        new_res.mem_size = uint32_t(memory_requirements.size);
        new_res.mem_alignment = uint32_t(memory_requirements.alignment);
        new_res.main = new_img;
        resources_by_memory_type[memory_type].push_back(int(all_resources.size()) - 1);
        image_to_resource[it->val] = int(all_resources.size()) - 1;
    }

    // Driver-quirk dedicated resources: computed heap offsets kept, fresh VkDeviceMemory at bind.
    std::vector<bool> dedicated_res(all_resources.size(), false);
    {
        static const char *const dedicated_images[] = {"Exposure Histogram"};
        for (auto it = std::begin(name_to_image_); it != std::end(name_to_image_); ++it) {
            const auto &[fgimg_main, fgimg_cold] = images_.GetUnsafe(it->val);
            const std::string_view iname(fgimg_cold.name.c_str());
            for (const char *dn : dedicated_images) {
                if (iname == dn && image_to_resource[it->val] != -1) {
                    dedicated_res[image_to_resource[it->val]] = true;
                }
            }
        }

        // Cross-queue (async section) resources: dedicated memory, never aliased
        for (const uint16_t bidx : cross_queue_buffers_) {
            if (buffer_to_resource[bidx] != -1) {
                dedicated_res[buffer_to_resource[bidx]] = true;
            }
        }
        for (const uint16_t iidx : cross_queue_images_) {
            if (image_to_resource[iidx] != -1) {
                dedicated_res[image_to_resource[iidx]] = true;
            }
        }
    }

    //
    // Allocate memory heaps, bind resources
    //
    for (int i = 0; i < 32; ++i) {
        if (resources_by_memory_type[i].empty()) {
            continue;
        }

        const int NodesCount = int(reordered_nodes_.size());
        std::vector<uint32_t> heap_tops(2 * NodesCount, 0);
        uint32_t total_heap_size = 0;

        for (int j = 0; j < int(resources_by_memory_type[i].size()); ++j) {
            int next_index = -1;
            float min_cost = FLT_MAX;
            for (const int res_index : resources_by_memory_type[i]) {
                const resource_t &res = all_resources[res_index];
                if (res.mem_offset != 0xffffffff) {
                    continue;
                }

                uint32_t lowest_offset = 0;
                for (int k = res.lifetime[0][0]; k < res.lifetime[0][1]; ++k) {
                    lowest_offset = std::max(lowest_offset, heap_tops[k]);
                }
                for (int k = NodesCount + res.lifetime[1][0]; k < NodesCount + res.lifetime[1][1]; ++k) {
                    lowest_offset = std::max(lowest_offset, heap_tops[k]);
                }

                // round to required alignment
                lowest_offset = res.mem_alignment * ((lowest_offset + res.mem_alignment - 1) / res.mem_alignment);

                const uint32_t heap_top = lowest_offset + res.mem_size;
                const uint32_t lifetime =
                    (res.lifetime[0][1] - res.lifetime[0][0]) + (res.lifetime[1][1] - res.lifetime[1][0]);
                const float cost = float(heap_top) / lifetime;

                if (cost < min_cost) {
                    min_cost = cost;
                    next_index = res_index;
                }
            }

            resource_t &res = all_resources[next_index];

            uint32_t lowest_offset = 0;
            for (int k = res.lifetime[0][0]; k < res.lifetime[0][1]; ++k) {
                lowest_offset = std::max(lowest_offset, heap_tops[k]);
            }
            for (int k = NodesCount + res.lifetime[1][0]; k < NodesCount + res.lifetime[1][1]; ++k) {
                lowest_offset = std::max(lowest_offset, heap_tops[k]);
            }

            // round to required alignment
            lowest_offset = res.mem_alignment * ((lowest_offset + res.mem_alignment - 1) / res.mem_alignment);
            res.mem_offset = lowest_offset;

            const uint32_t heap_top = lowest_offset + res.mem_size;
            total_heap_size = std::max(total_heap_size, heap_top);

            for (int k = res.lifetime[0][0]; k < res.lifetime[0][1]; ++k) {
                heap_tops[k] = heap_top;
            }
            for (int k = NodesCount + res.lifetime[1][0]; k < NodesCount + res.lifetime[1][1]; ++k) {
                heap_tops[k] = heap_top;
            }
        }

        VkMemoryAllocateInfo mem_alloc_info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mem_alloc_info.allocationSize = total_heap_size;
        mem_alloc_info.memoryTypeIndex = i;
        const void **pp_next = &mem_alloc_info.pNext;

        VkMemoryPriorityAllocateInfoEXT prio_info = {VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT};
        prio_info.priority = 1.0f; // highest priority
        if (api.pageable_memory_supported) {
            (*pp_next) = &prio_info;
            pp_next = &prio_info.pNext;
        }

        VkMemoryAllocateFlagsInfoKHR additional_flags = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO_KHR};
        additional_flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT_KHR;
        if (api.raytracing_supported) {
            (*pp_next) = &additional_flags;
            pp_next = &additional_flags.pNext;
        }

        auto &heap = memory_heaps_.emplace_back();
        heap.size = total_heap_size;

        // TODO: Handle failure properly
        VkResult result = api.vkAllocateMemory(api.device, &mem_alloc_info, nullptr, &heap.mem);
        if (result != VK_SUCCESS) {
            ctx_.log()->Error("Failed to allocate memory!");
            return false;
        }

        // Value copy: the dedicated branch below emplaces into memory_heaps_ (may reallocate).
        const VkDeviceMemory heap_mem = heap.mem;
        // Index of this iteration's shared heap, captured before the loop: the dedicated branch
        // pushes fresh heaps, so size()-1 inside the loop would name those instead.
        const uint8_t heap_idx = uint8_t(memory_heaps_.size() - 1);

        for (const int res_index : resources_by_memory_type[i]) {
            resource_t &res = all_resources[res_index];
            // NV-Linux quirk: heap-resident Exposure Histogram under levelized layouts corrupts
            // late-frame state; it gets fresh dedicated memory instead. Cross-queue resources
            // (async sections) are dedicated for the same reason: no heap aliasing.
            if (dedicated_res[res_index]) {
                VkMemoryAllocateInfo fresh_info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                fresh_info.allocationSize = res.mem_size;
                fresh_info.memoryTypeIndex = uint32_t(i);
                // Match the shared-heap path: device-address-capable memory for SHADER_DEVICE_ADDRESS
                // buffers (cross-queue / dedicated resources otherwise miss the flag).
                VkMemoryAllocateFlagsInfoKHR fresh_flags = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO_KHR};
                fresh_flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT_KHR;
                if (api.raytracing_supported) {
                    fresh_info.pNext = &fresh_flags;
                }
                VkDeviceMemory fresh_mem = VK_NULL_HANDLE;
                const VkResult fres = api.vkAllocateMemory(api.device, &fresh_info, nullptr, &fresh_mem);
                if (fres != VK_SUCCESS) {
                    ctx_.log()->Error("Failed to allocate dedicated memory!");
                    return false;
                }
                if (res.type == eFgResType::Buffer) {
                    result = api.vkBindBufferMemory(api.device, std::get<Ren::BufferMain>(res.main).buf, fresh_mem, 0);
                } else {
                    result = api.vkBindImageMemory(api.device, std::get<Ren::ImageMain>(res.main).img, fresh_mem, 0);
                }
                if (result != VK_SUCCESS) {
                    ctx_.log()->Error("Failed to bind dedicated memory!");
                    return false;
                }
                Ren::MemHeap &fresh_heap = memory_heaps_.emplace_back();
                fresh_heap.mem = fresh_mem;
                fresh_heap.size = res.mem_size;
                res.mem_heap = uint8_t(memory_heaps_.size() - 1);
                res.mem_offset = 0;
                continue;
            }
            res.mem_heap = heap_idx;
            if (res.type == eFgResType::Buffer) {
                result = api.vkBindBufferMemory(api.device, std::get<Ren::BufferMain>(res.main).buf, heap_mem,
                                                res.mem_offset);
            } else if (res.type == eFgResType::Image) {
                result =
                    api.vkBindImageMemory(api.device, std::get<Ren::ImageMain>(res.main).img, heap_mem, res.mem_offset);
            }
            if (result != VK_SUCCESS) {
                ctx_.log()->Error("Failed to bind memory!");
                return false;
            }
        }
    }

    for (auto it = std::begin(name_to_buffer_); it != std::end(name_to_buffer_); ++it) {
        const auto &[fgbuf_main, fgbuf_cold] = buffers_.GetUnsafe(it->val);
        if (fgbuf_cold.external || !fgbuf_cold.lifetime.is_used()) {
            continue;
        }
        fgbuf_cold.alias_of = -1;
        assert(!fgbuf_main.handle);
        if (buffer_to_resource[it->val] != -1) {
            const resource_t &resource = all_resources[buffer_to_resource[it->val]];
            Ren::MemAllocation alloc = {resource.mem_offset, resource.mem_size, resource.mem_heap};
            fgbuf_main.handle =
                ctx_.CreateBuffer(fgbuf_cold.name, fgbuf_cold.desc.type, std::get<Ren::BufferMain>(resource.main),
                                  std::move(alloc), fgbuf_cold.desc.size, 16);
        } else {
            const Ren::Bitmask<Ren::eBufFlags> buf_flags =
                std::find(begin(cross_queue_buffers_), end(cross_queue_buffers_), it->val) !=
                    end(cross_queue_buffers_)
                ? Ren::Bitmask<Ren::eBufFlags>(Ren::eBufFlags::CrossQueue)
                : Ren::Bitmask<Ren::eBufFlags>();
            fgbuf_main.handle = ctx_.CreateBuffer(fgbuf_cold.name, fgbuf_cold.desc.type, fgbuf_cold.desc.size, 16,
                                                  nullptr, buf_flags);
        }

        const auto &[buf_main, buf_cold] = storages.buffers[fgbuf_main.handle];
        for (int i = 0; i < int(fgbuf_cold.desc.views.size()); ++i) {
            const int view_index = Buffer_AddView(api, buf_main, buf_cold, fgbuf_cold.desc.views[i]);
            assert(view_index == i);
        }
    }
    for (auto it = std::begin(name_to_image_); it != std::end(name_to_image_); ++it) {
        const auto &[fgimg_main, fgimg_cold] = images_.GetUnsafe(it->val);
        if (fgimg_cold.external || !fgimg_cold.lifetime.is_used()) {
            continue;
        }
        fgimg_cold.alias_of = -1;
        assert(!fgimg_main.handle_to_own);
        assert(image_to_resource[it->val] != -1);

        const resource_t &resource = all_resources[image_to_resource[it->val]];
        Ren::MemAllocation alloc = {resource.mem_offset, resource.mem_size, resource.mem_heap};

        fgimg_main.handle_to_own = ctx_.CreateImage(fgimg_cold.name, fgimg_cold.desc,
                                                    std::get<Ren::ImageMain>(resource.main), std::move(alloc));
        fgimg_main.handle_to_use = fgimg_main.handle_to_own;

        const auto &[img_main, img_cold] = storages.images[fgimg_main.handle_to_own];
        Image_SetSampling(ctx_.api(), img_main, img_cold, fgimg_cold.desc.sampling, ctx_.log());
        Image_AddDefaultViews(ctx_.api(), img_main, img_cold, ctx_.log());

        for (int i = 0; i < int(fgimg_cold.desc.views.size()); ++i) {
            const auto &v = fgimg_cold.desc.views[i];
            const int view_index = Image_AddView(ctx_.api(), img_main, img_cold, v.format, v.mip_level, v.mip_count,
                                                 v.base_layer, v.layer_count);
            assert(view_index == i + 1);
        }
    }

    //
    // Memory aliasing barriers for overlapped regions
    //
    struct region_t {
        uint32_t offset, size;
        FgResHandle res;
        int node = -1; // node index where the region was deactivated (alias-order edges)
    };
    std::vector<region_t> deactivated_regions;
    for (int j = 0; j < 2; ++j) {
        // Reset resources
        for (auto it = std::begin(name_to_buffer_); it != std::end(name_to_buffer_); ++it) {
            const auto &[fgbuf_main, fgbuf_cold] = buffers_.GetUnsafe(it->val);
            buffers_.SetGeneration(it->val, 0);
            fgbuf_cold.used_in_stages = {};
        }
        for (auto it = std::begin(name_to_image_); it != std::end(name_to_image_); ++it) {
            const auto &[fgimg_main, fgimg_cold] = images_.GetUnsafe(it->val);
            images_.SetGeneration(it->val, 0);
            fgimg_cold.used_in_stages = {};
        }
        for (int i = 0; i < int(reordered_nodes_.size()); ++i) {
            FgNode *node = reordered_nodes_[i];
            for (const FgResource &res : node->input_) {
                if (res.type == eFgResType::Buffer) {
                    const auto &[fgbuf_main, fgbuf_cold] = buffers_[FgBufROHandle{res.opaque_handle}];
                    if (fgbuf_cold.external) {
                        continue;
                    }
                    const auto &[buf_main, buf_cold] = storages.buffers[fgbuf_main.handle];
                    const Ren::MemAllocation &alloc = buf_cold.alloc;
                    if (alloc.pool == 0xffff) {
                        // this is dedicated allocation
                        continue;
                    }
                    assert(buffer_to_resource[res.opaque_handle.index] != -1);
                    const resource_t &r = all_resources[buffer_to_resource[res.opaque_handle.index]];
                    if (r.lifetime[j][1] == i + 1 &&
                        (i != int(reordered_nodes_.size()) - 1 || r.lifetime[!j][0] != 0)) {
                        deactivated_regions.push_back(region_t{alloc.offset, alloc.block, res, i});
                    }
                } else if (res.type == eFgResType::Image) {
                    const auto &[fgimg_main, fgimg_cold] = images_[FgImgROHandle{res.opaque_handle}];
                    if (fgimg_cold.external) {
                        continue;
                    }
                    const auto &[img_main, img_cold] = storages.images[fgimg_main.handle_to_own];
                    const Ren::MemAllocation &alloc = img_cold.alloc;
                    if (alloc.pool == 0xffff) {
                        // this is dedicated allocation
                        continue;
                    }
                    assert(image_to_resource[res.opaque_handle.index] != -1);
                    const resource_t &r = all_resources[image_to_resource[res.opaque_handle.index]];
                    if (r.lifetime[j][1] == i + 1 &&
                        (i != int(reordered_nodes_.size()) - 1 || r.lifetime[!j][0] != 0)) {
                        deactivated_regions.push_back(region_t{alloc.offset, alloc.block, res, i});
                    }
                }
            }
            for (const FgResource &res : node->output_) {
                FgAllocRes *this_res = nullptr;
                const Ren::MemAllocation *this_alloc = nullptr;
                bool deactivate = false;
                if (res.type == eFgResType::Buffer) {
                    const auto &[fgbuf_main, fgbuf_cold] = buffers_[FgBufRWHandle{res.opaque_handle}];
                    this_res = &fgbuf_cold;

                    buffers_.SetGeneration(res.opaque_handle.index, res.opaque_handle.generation + 1);
                    if (fgbuf_main.handle) {
                        const auto &[buf_main, buf_cold] = storages.buffers[fgbuf_main.handle];
                        this_alloc = &buf_cold.alloc;
                        if (buffer_to_resource[res.opaque_handle.index] != -1) {
                            const resource_t &r = all_resources[buffer_to_resource[res.opaque_handle.index]];
                            deactivate = (r.lifetime[j][1] == i + 1 &&
                                          (i != int(reordered_nodes_.size()) - 1 || r.lifetime[!j][0] != 0));
                        }
                    }
                } else if (res.type == eFgResType::Image) {
                    const auto &[fgimg_main, fgimg_cold] = images_[FgImgRWHandle{res.opaque_handle}];
                    this_res = &fgimg_cold;

                    images_.SetGeneration(res.opaque_handle.index, res.opaque_handle.generation + 1);
                    if (fgimg_main.handle_to_own) {
                        const auto &[img_main, img_cold] = storages.images[fgimg_main.handle_to_own];
                        this_alloc = &img_cold.alloc;
                        if (image_to_resource[res.opaque_handle.index] != -1) {
                            const resource_t &r = all_resources[image_to_resource[res.opaque_handle.index]];
                            deactivate = (r.lifetime[j][1] == i + 1 &&
                                          (i != int(reordered_nodes_.size()) - 1 || r.lifetime[!j][0] != 0));
                        }
                    }
                }

                if (!this_res || this_res->external) {
                    continue;
                }
                assert(this_alloc);
                if (!this_alloc || this_alloc->pool == 0xffff) {
                    // this is dedicated allocation
                    continue;
                }

                if (this_res->lifetime.first_used_node() == i) { // Resource activation
                    // Remove from deactivated regions
                    for (auto it = begin(deactivated_regions); it != end(deactivated_regions);) {
                        if (it->res.type == res.type && it->res.index == res.opaque_handle.index) {
                            it = deactivated_regions.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    // Find overlapping regions
                    for (auto it = begin(deactivated_regions); it != end(deactivated_regions);) {
                        assert(it->res.type != res.type || it->res.index != res.opaque_handle.index);
                        FgAllocRes *other_res = nullptr;
                        if (it->res.type == eFgResType::Buffer) {
                            const auto &[fgbuf_main, fgbuf_cold] = buffers_.GetUnsafe(it->res.index);
                            other_res = &fgbuf_cold;

                            const Ren::BufferCold &buf_cold = storages.buffers[fgbuf_main.handle].second;
                            if (buf_cold.alloc.pool != this_alloc->pool) {
                                ++it;
                                continue;
                            }
                        } else if (it->res.type == eFgResType::Image) {
                            const auto &[fgimg_main, fgimg_cold] = images_.GetUnsafe(it->res.index);
                            other_res = &fgimg_cold;

                            const Ren::ImageCold &img_cold = storages.images[fgimg_main.handle_to_own].second;
                            if (img_cold.alloc.pool != this_alloc->pool) {
                                ++it;
                                continue;
                            }
                        }
                        if (it->offset < this_alloc->offset + this_alloc->block &&
                            it->offset + it->size > this_alloc->offset) {
                            // insert_sorted dedups within the list: every activation overlapping an
                            // old region gets it in overlaps_with (per-(new,old)-pair runtime barrier).
                            insert_sorted(this_res->overlaps_with, it->res);
                            // Ordering edge for ComputeBatches: the old region's last access
                            // precedes the new activation.
                            if (it->node != -1 && it->node < i) {
                                Ren::SmallVectorImpl<int16_t> &succ = alias_order_edges_[it->node];
                                const int16_t target = int16_t(i);
                                const auto sit = std::lower_bound(std::begin(succ), std::end(succ), target);
                                if (sit == std::end(succ) || target < (*sit)) {
                                    succ.insert(sit, target);
                                }
                            }
                            other_res->aliased_in_stages |= StagesForState(res.desired_state);

                            if (this_alloc->offset > it->offset &&
                                this_alloc->offset + this_alloc->block < it->offset + it->size) {
                                // current region splits overlapped in two
                                region_t new_region;
                                new_region.offset = this_alloc->offset + this_alloc->block;
                                new_region.size = it->offset + it->size - new_region.offset;
                                new_region.res = it->res;
                                new_region.node = it->node; // split fragments must keep recording alias-order edges

                                it->size = this_alloc->offset - it->offset;
                                const ptrdiff_t dist = std::distance(begin(deactivated_regions), it);
                                deactivated_regions.push_back(new_region);
                                it = begin(deactivated_regions) + dist + 1;
                            } else if (this_alloc->offset <= it->offset) {
                                // simple overlap from left side
                                const uint32_t end = it->offset + it->size;
                                it->offset = this_alloc->offset + this_alloc->block;
                                if (end > it->offset) {
                                    it->size = end - it->offset;
                                    ++it;
                                } else {
                                    it = deactivated_regions.erase(it);
                                }
                            } else {
                                // simple overlap from right side
                                assert(this_alloc->offset > it->offset);
                                it->size = this_alloc->offset - it->offset;
                                ++it;
                            }
                        } else {
                            ++it;
                        }
                    }
                }
                if (deactivate) {
                    deactivated_regions.push_back(region_t{this_alloc->offset, this_alloc->block, res, i});
                }
            }
        }
    }

    all_resources.clear(); // success signal: empties the SCOPE_EXIT cleanup above

    return true;
}

void Eng::FgBuilder::ClearResources_MemHeaps() {
    const Ren::StoragesRef &storages = ctx_.storages();
    Ren::CommandBuffer cmd_buf = ctx_.BegTempSingleTimeCommands();
    //
    // Simulate execution over 2 frames, but perform clear instead of actual work
    //
    for (int j = 0; j < 2; ++j) {
        Ren::DebugMarker exec_marker(ctx_.api(), cmd_buf, "Eng::FgBuilder::ClearResources_MemHeaps");

        // Swap history images
        for (auto it = std::begin(name_to_image_); it != std::end(name_to_image_); ++it) {
            const auto &[fgimg_main, fgimg_cold] = images_.GetUnsafe(it->val);
            if (fgimg_cold.history_index != 0xffff) {
                const auto &[hist_main, hist_cold] = images_.GetUnsafe(fgimg_cold.history_index);
                if (hist_main.handle_to_use) {
                    assert(hist_cold.lifetime.is_used());
                    std::swap(fgimg_main.handle_to_use, hist_main.handle_to_use);
                }
            }
        }
        // Reset resources
        for (auto it = std::begin(name_to_buffer_); it != std::end(name_to_buffer_); ++it) {
            buffers_.SetGeneration(it->val, 0);

            const auto &[fgbuf_main, fgbuf_cold] = buffers_.GetUnsafe(it->val);
            fgbuf_cold.used_in_stages = {};
            if (fgbuf_main.handle) {
                const auto &[buf_main, buf_cold] = storages.buffers[fgbuf_main.handle];
                fgbuf_cold.used_in_stages = StagesForState(buf_main.resource_state);
            }
        }
        for (auto it = std::begin(name_to_image_); it != std::end(name_to_image_); ++it) {
            images_.SetGeneration(it->val, 0);

            const auto &[fgimg_main, fgimg_cold] = images_.GetUnsafe(it->val);
            fgimg_cold.used_in_stages = {};
            if (fgimg_main.handle_to_use) {
                const auto &[img_main, img_cold] = storages.images[fgimg_main.handle_to_use];
                fgimg_cold.used_in_stages = StagesForState(img_main.resource_state);
            }
        }

#if defined(REN_GL_BACKEND)
        rast_state_.Apply();
#endif

        for (int i = 0; i < int(reordered_nodes_.size()); ++i) {
            const FgNode *node = reordered_nodes_[i];

            Ren::DebugMarker _(ctx_.api(), cmd_buf, node->name());

            Ren::SmallVector<Ren::TransitionInfo, 32> res_transitions;
            Ren::Bitmask<Ren::eStage> src_stages, dst_stages;
            Ren::SmallVector<const void *, 64> seen; // physical resources already handled for this node

            std::vector<Ren::BufferHandle> bufs_to_clear;
            std::vector<Ren::ImageHandle> imgs_to_clear;

            for (const FgResource &res : node->output_) {
                if (res.type == eFgResType::Buffer) {
                    const auto &[fgbuf_main, fgbuf_cold] = buffers_[FgBufROHandle{res.opaque_handle}];
                    if (!fgbuf_cold.external) {
                        bufs_to_clear.push_back(fgbuf_main.handle);
                        HandleResourceTransition(res, res_transitions, src_stages, dst_stages, seen);
                    }
                    buffers_.SetGeneration(res.opaque_handle.index, res.opaque_handle.generation + 1);
                } else if (res.type == eFgResType::Image) {
                    const auto &[fgimg_main, fgimg_cold] = images_[FgImgROHandle{res.opaque_handle}];
                    if (!fgimg_cold.external) {
                        imgs_to_clear.push_back(fgimg_main.handle_to_use);
                        HandleResourceTransition(res, res_transitions, src_stages, dst_stages, seen);
                    }
                    images_.SetGeneration(res.opaque_handle.index, res.opaque_handle.generation + 1);
                }
            }
            TransitionResourceStates(ctx_.api(), storages, cmd_buf, Ren::AllStages, Ren::AllStages, res_transitions);
            for (const Ren::BufferHandle buf : bufs_to_clear) {
                const Ren::BufferMain &buf_main = storages.buffers[buf].first;
                if (buf_main.resource_state == Ren::eResState::CopyDst) {
                    ClearBuffer_AsTransfer(buf, cmd_buf);
                } else if (buf_main.resource_state == Ren::eResState::UnorderedAccess) {
                    ClearBuffer_AsStorage(buf, cmd_buf);
                } else if (buf_main.resource_state == Ren::eResState::BuildASWrite) {
                    // NOTE: Skipped
                } else {
                    assert(false);
                }
            }
            for (Ren::ImageHandle img : imgs_to_clear) {
                const Ren::ImageMain &img_main = storages.images[img].first;
                if (img_main.resource_state == Ren::eResState::CopyDst) {
                    ClearImage_AsTransfer(img, cmd_buf);
                } else if (img_main.resource_state == Ren::eResState::UnorderedAccess) {
                    ClearImage_AsStorage(img, cmd_buf);
                } else if (img_main.resource_state == Ren::eResState::RenderTarget ||
                           img_main.resource_state == Ren::eResState::DepthWrite) {
                    ClearImage_AsTarget(img, cmd_buf);
                } else {
                    assert(false);
                }
            }
        }
    }
    ctx_.EndTempSingleTimeCommands(cmd_buf);
}

void Eng::FgBuilder::ReleaseMemHeaps() {
    const Ren::ApiContext &api = ctx_.api();
    api.vkDeviceWaitIdle(api.device);
    for (Ren::MemHeap &heap : memory_heaps_) {
        api.vkFreeMemory(api.device, heap.mem, nullptr);
    }
    memory_heaps_.clear();
}
