// Included by mp4_upscale.c. Access is serialized by up_mx. The active
// frame always remains authoritative for history, jitter and writeback.
#include "mp4_dlaa_policy.h"

static struct {
    bool enabled, checked, active, pressure, retry_reset;
    PFN_vkGetDeviceImageMemoryRequirements requirements;
    TexBackend input[3];
    uint64_t retiring, until, peak, copied, direct, checks, allocations, drops;
    unsigned cooldown;
} pad;

static bool pad_supported(void) {
    if (pad.checked) return pad.requirements != NULL;
    pad.checked = true;
    if (g_vkc.api < VK_API_VERSION_1_3) return false;
    uint32_t n = 0;
    if (vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &n, NULL) != VK_SUCCESS || !n) return false;
    VkExtensionProperties *ext = calloc(n, sizeof *ext);
    if (!ext) return false;
    bool budget = false;
    if (vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &n, ext) == VK_SUCCESS)
        for (uint32_t i = 0; i < n; ++i)
            if (!strcmp(ext[i].extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) budget = true;
    free(ext);
    if (!budget) return false;
    const VkFormat formats[] = {VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_R16G16_SFLOAT};
    for (int i = 0; i < 3; ++i) {
        VkFormatProperties caps;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, formats[i], &caps);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((caps.optimalTilingFeatures & need) != need) return false;
    }
    pad.requirements = (PFN_vkGetDeviceImageMemoryRequirements)vkGetDeviceProcAddr(g_vk.dev, "vkGetDeviceImageMemoryRequirements");
    return pad.requirements != NULL;
}

static bool pad_sources(const Mp4UpscaleFrame *f) {
    TexBackend *src[] = {f->color, f->depth, f->mv};
    for (int i = 0; i < 3; ++i) {
        TexBackend *t = src[i];
        if (!t || !t->image || t->width < f->render_w || t->height < f->render_h || t->samples != 1) return false;
        // exec.c mp4_mv_image always creates the MV image with TRANSFER_SRC, but leaves usage zero.
        if ((i != 2 || t->usage) && !(t->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return false;
    }
    return f->color->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && f->depth->format == VK_FORMAT_D24_UNORM_S8_UINT &&
           f->mv->format == VK_FORMAT_R16G16_SFLOAT;
}

static void pad_retire(TexBackend *t) {
    if (!t->image) return;
    VmaAllocationInfo a;
    vmaGetAllocationInfo(g_vk.vma, t->mem, &a);
    pad.retiring += a.size;
    pad.until = vk_pending_seq() + VK_DEAD_MARGIN;
    vk_views_forget(t);
    vk_defer_image(t->image, t->mem);
    memset(t, 0, sizeof *t);
    ++pad.drops;
}

static void pad_release(void) {
    for (int i = 0; i < 3; ++i) pad_retire(&pad.input[i]);
    pad.active = false;
}

static bool pad_admit(uint64_t extra) {
    VkPhysicalDeviceMemoryBudgetPropertiesEXT q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 m = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &q};
    vkGetPhysicalDeviceMemoryProperties2(g_vk.phys, &m);
    uint64_t budget = 0, used = 0;
    for (uint32_t i = 0; i < m.memoryProperties.memoryHeapCount; ++i) {
        VkMemoryHeap heap = m.memoryProperties.memoryHeaps[i];
        if (!(heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
        if (budget || q.heapBudget[i] < 1048576 || q.heapBudget[i] > heap.size) return false;
        budget = q.heapBudget[i];
        used = q.heapUsage[i];
    }
    if (used > pad.peak) pad.peak = used;
    if (vk_completed_seq() >= pad.until) pad.retiring = 0;
    // Conservatively allow for delayed reporting of in-flight retirements.
    return pad_room(budget, used, extra + pad.retiring, &pad.pressure);
}

static bool pad_prepare(VkCommandBuffer cb, const Mp4UpscaleFrame *f) {
    PadSize size = pad_extent(f->render_w, f->render_h);
    if (!size.w || !pad_sources(f) || !pad_supported()) return false;
    bool copy = f->render_w != size.w || f->render_h != size.h;
    bool resize = !dl.out.image || dl.out.width != size.w || dl.out.height != size.h;
    if (pad.active && resize) return false;  // settle on exact DLAA before switching tiers
    bool scratch = copy && !pad.input[0].image;
    if (pad.active && !scratch && ++pad.checks % 30) return true;

    TexBackend *targets[] = {&pad.input[0], &pad.input[1], &pad.input[2], &dl.out};
    VkFormat formats[] = {f->color->format, f->depth->format, f->mv->format, VK_FORMAT_R16G16B16A16_SFLOAT};
    VkImageCreateInfo ci[4];
    int start = scratch ? 0 : 3, end = resize ? 4 : 3;
    uint64_t bytes = 0;
    for (int i = start; i < end; ++i) {
        ci[i] = (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = formats[i], .extent = {size.w, size.h, 1}, .mipLevels = 1, .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | (i == 3 ? VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                                                           : VK_IMAGE_USAGE_TRANSFER_DST_BIT)};
        VkDeviceImageMemoryRequirements req = {.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = &ci[i]};
        VkMemoryRequirements2 result = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        pad.requirements(g_vk.dev, &req, &result);
        VkMemoryRequirements r = result.memoryRequirements;
        if (!r.size || !r.alignment) return false;
        bytes += (r.size + r.alignment - 1) & ~(r.alignment - 1);
    }
    uint64_t weight = ((uint64_t)size.w * size.h + 8191) / 8192;
    if (!pad_admit(bytes + (pad.active ? 0 : (weight < 96 ? 96 : weight) * 1048576))) return false;
    for (int i = start; i < end; ++i) {
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT | VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
        TexBackend t = {.width = size.w, .height = size.h, .depth = 1, .layers = 1, .levels = 1, .samples = 1,
            .format = formats[i], .base_type = VK_IMAGE_VIEW_TYPE_2D, .usage = ci[i].usage, .storage = i == 3,
            .aspect = i == 1 ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT};
        VmaAllocationInfo alloc;
        if (vmaCreateImage(g_vk.vma, &ci[i], &ai, &t.image, &t.mem, &alloc) != VK_SUCCESS) return false;
        pad_retire(targets[i]);
        *targets[i] = t;
        ++pad.allocations;
        vk_image_init_layout(cb, t.image, t.aspect);
        LOG("[dlaa-pad] image %d %ux%u bytes %llu\n", i, size.w, size.h, (unsigned long long)alloc.size);
    }
    return true;
}

static void pad_copy(VkCommandBuffer cb, Mp4UpscaleFrame *frame) {
    TexBackend **slots[] = {&frame->color, &frame->depth, &frame->mv};
    int w = frame->render_w, h = frame->render_h, W = dl.out.width, H = dl.out.height;
    vk_full_barrier(cb);
    for (int i = 0; i < 3; ++i) {
        VkImageAspectFlags aspect = i == 1 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageBlit bl[4];
        int n = 0;
        // Exact interior plus the last column, last row and corner repeated into the margins.
        for (int y = 0; y <= (h < H); ++y)
            for (int x = 0; x <= (w < W); ++x)
                bl[n++] = (VkImageBlit){.srcSubresource = {aspect, 0, 0, 1},
                    .srcOffsets = {{x ? w-1 : 0, y ? h-1 : 0, 0}, {w, h, 1}},
                    .dstSubresource = {aspect, 0, 0, 1},
                    .dstOffsets = {{x ? w : 0, y ? h : 0, 0}, {x ? W : w, y ? H : h, 1}}};
        rec_CmdBlitImage(cb, (*slots[i])->image, VK_IMAGE_LAYOUT_GENERAL, pad.input[i].image,
                         VK_IMAGE_LAYOUT_GENERAL, n, bl, VK_FILTER_NEAREST);
        *slots[i] = &pad.input[i];
    }
    frame->render_w = W;
    frame->render_h = H;
}
