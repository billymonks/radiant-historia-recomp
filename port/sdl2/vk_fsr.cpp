/* AMD FSR 3 / 4 for the Vulkan renderer (vk_fsr.h). Loads AMD's signed libraries; their headers
 * are in port/third_party/ffx_api. */
#ifdef RH_VULKAN

#include "vk_fsr.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

extern "C" {
#include "port/log.h"
}

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "api/include/ffx_api.h"
#include "api/include/ffx_api_types.h"
#include "api/include/vk/ffx_api_vk.h"
#include "upscalers/include/ffx_upscale.h"

static struct {
    BOOL tried, loaded, failed;
    HMODULE lib;
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxConfigure configure;
    PfnFfxQuery query;
    PfnFfxDispatch dispatch;
    ffxContext ctx;
    int rw, rh, ow, oh;
    int phase, phases;
    BOOL fresh; /* nothing dispatched since the context was made */
    char name[64];
} F;

static void Message(uint32_t type, const wchar_t *msg) {
    char s[512];
    size_t i;
    for (i = 0; i + 1 < sizeof s && msg[i]; i++) s[i] = msg[i] < 128 ? (char)msg[i] : '?';
    s[i] = '\0';
    Port_Log("FSR %s: %s\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", s);
}

BOOL VkFsr_Available(void) {
    wchar_t path[MAX_PATH + 64];
    DWORD n;
    wchar_t *slash;
    if (F.tried) return F.loaded;
    F.tried = TRUE;
    /* Load it by its full path beside the program, so that no other folder is searched. */
    n = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return FALSE;
    slash = wcsrchr(path, L'\\');
    if (!slash) return FALSE;
    wcscpy(slash + 1, L"amd_fidelityfx_loader_vk.dll");
    F.lib = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!F.lib) return FALSE;
    F.create = (PfnFfxCreateContext)GetProcAddress(F.lib, "ffxCreateContext");
    F.destroy = (PfnFfxDestroyContext)GetProcAddress(F.lib, "ffxDestroyContext");
    F.configure = (PfnFfxConfigure)GetProcAddress(F.lib, "ffxConfigure");
    F.query = (PfnFfxQuery)GetProcAddress(F.lib, "ffxQuery");
    F.dispatch = (PfnFfxDispatch)GetProcAddress(F.lib, "ffxDispatch");
    if (!F.create || !F.destroy || !F.query || !F.dispatch) {
        FreeLibrary(F.lib);
        F.lib = NULL;
        return FALSE;
    }
    F.loaded = TRUE;
    return TRUE;
}

static void Destroy(void) {
    if (!F.ctx) return;
    Vk_Flush(TRUE);
    vkDeviceWaitIdle(gVk.dev);
    F.destroy(&F.ctx, NULL);
    F.ctx = NULL;
    F.rw = F.rh = F.ow = F.oh = 0;
}

BOOL VkFsr_Size(int rw, int rh, int ow, int oh) {
    ffxCreateBackendVKDesc backend = {};
    ffxCreateContextDescUpscaleVersion version = {};
    ffxCreateContextDescUpscale up = {};
    ffxQueryGetProviderVersion pv = {};
    ffxQueryDescUpscaleGetJitterPhaseCount pc = {};
    ffxReturnCode_t rc;
    int32_t phases = 0;
    if (F.failed || !VkFsr_Available()) return FALSE;
    if (F.ctx && F.rw == rw && F.rh == rh && F.ow == ow && F.oh == oh) return TRUE;
    Destroy();
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backend.deviceContext.vkDevice = gVk.dev;
    backend.deviceContext.vkPhysicalDevice = gVk.phys;
    backend.deviceContext.vkDeviceProcAddr = vkGetDeviceProcAddr;
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    version.version = FFX_UPSCALER_VERSION;
    up.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    /* The colours are the DS's 6 bits a channel as shown, not linear light. There is no exposure
     * value. */
    up.flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    up.maxRenderSize.width = (uint32_t)rw;
    up.maxRenderSize.height = (uint32_t)rh;
    up.maxUpscaleSize.width = (uint32_t)ow;
    up.maxUpscaleSize.height = (uint32_t)oh;
    up.fpMessage = Message;
    up.header.pNext = &backend.header;
    backend.header.pNext = &version.header;
    rc = F.create(&F.ctx, &up.header, NULL);
    if (rc != FFX_API_RETURN_OK || !F.ctx) {
        Port_Log("FSR: no upscaler for this graphics chip (error %u): FSR 1\n", (unsigned)rc);
        F.ctx = NULL;
        F.failed = TRUE;
        return FALSE;
    }
    F.rw = rw;
    F.rh = rh;
    F.ow = ow;
    F.oh = oh;
    F.fresh = TRUE;
    F.phase = 0;
    pc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    pc.renderWidth = (uint32_t)rw;
    pc.displayWidth = (uint32_t)ow;
    pc.pOutPhaseCount = &phases;
    if (F.query(&F.ctx, &pc.header) != FFX_API_RETURN_OK || phases < 1) phases = 8 * (ow / rw + 1) * (ow / rw + 1);
    F.phases = phases;
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (F.query(&F.ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName) {
        char now[64];
        snprintf(now, sizeof now, "FSR %s", pv.versionName);
        if (strcmp(now, F.name) != 0) Port_Log("Upscaler: AMD %s\n", now);
        snprintf(F.name, sizeof F.name, "%s", now);
    } else {
        snprintf(F.name, sizeof F.name, "FSR 3");
    }
    return TRUE;
}

const char *VkFsr_Name(void) {
    return F.ctx ? F.name : "";
}

void VkFsr_Jitter(float *jx, float *jy) {
    ffxQueryDescUpscaleGetJitterOffset q = {};
    *jx = *jy = 0.0f;
    if (!F.ctx) return;
    q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
    q.index = F.phase;
    q.phaseCount = F.phases;
    q.pOutX = jx;
    q.pOutY = jy;
    if (F.query(&F.ctx, &q.header) != FFX_API_RETURN_OK) *jx = *jy = 0.0f;
    F.phase = (F.phase + 1) % (F.phases > 0 ? F.phases : 1);
}

static FfxApiResource Resource(const VkImg *im, uint32_t usage, uint32_t state) {
    FfxApiResource r = {};
    if (!im || !im->img) return r;
    r.resource = (void *)im->img;
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = ffxApiGetSurfaceFormatVK(im->fmt);
    r.description.width = (uint32_t)im->w;
    r.description.height = (uint32_t)im->h;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    r.description.usage = usage;
    r.state = state;
    return r;
}

BOOL VkFsr_Dispatch(VkImg *color, VkImg *depth, VkImg *motion, VkImg *react, VkImg *out, float jx, float jy, BOOL reset,
                    float ms) {
    ffxDispatchDescUpscale d = {};
    ffxReturnCode_t rc;
    if (!F.ctx) return FALSE;
    Vk_ImgTo(color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    Vk_ImgTo(depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    Vk_ImgTo(motion, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (react) Vk_ImgTo(react, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    Vk_ImgTo(out, VK_IMAGE_LAYOUT_GENERAL);
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = (void *)Vk_Cmd();
    d.color = Resource(color, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.depth = Resource(depth, FFX_API_RESOURCE_USAGE_DEPTHTARGET | FFX_API_RESOURCE_USAGE_STENCILTARGET,
                       FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.motionVectors = Resource(motion, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.reactive = Resource(react, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    d.output = Resource(out, FFX_API_RESOURCE_USAGE_UAV, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    d.jitterOffset.x = jx;
    d.jitterOffset.y = jy;
    d.motionVectorScale.x = 1.0f; /* already in pixels */
    d.motionVectorScale.y = 1.0f;
    d.renderSize.width = (uint32_t)F.rw;
    d.renderSize.height = (uint32_t)F.rh;
    d.upscaleSize.width = (uint32_t)F.ow;
    d.upscaleSize.height = (uint32_t)F.oh;
    d.enableSharpening = true;
    d.sharpness = 0.25f;
    d.frameTimeDelta = ms < 1.0f ? 1.0f : ms > 100.0f ? 100.0f : ms;
    d.preExposure = 1.0f;
    d.reset = reset || F.fresh;
    /* Depth is the DS's z over w, with 0 nearest. Only the game's matrices hold the real planes and
     * angle, so these are plausible values. */
    d.cameraNear = 1.0f;
    d.cameraFar = 1000.0f;
    d.cameraFovAngleVertical = 0.8f;
    d.viewSpaceToMetersFactor = 1.0f;
    d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
    rc = F.dispatch(&F.ctx, &d.header);
    F.fresh = FALSE;
    if (rc != FFX_API_RETURN_OK) {
        Port_Log("FSR: the upscale failed (error %u): FSR 1\n", (unsigned)rc);
        F.failed = TRUE;
        return FALSE;
    }
    return TRUE;
}

void VkFsr_Shutdown(void) {
    if (gVk.dev) Destroy();
    F.ctx = NULL;
    F.failed = FALSE; /* try again with another device */
    F.name[0] = '\0';
}

#else /* AMD's libraries are for Windows only */

BOOL VkFsr_Available(void) { return FALSE; }
BOOL VkFsr_Size(int rw, int rh, int ow, int oh) {
    (void)rw, (void)rh, (void)ow, (void)oh;
    return FALSE;
}
const char *VkFsr_Name(void) { return ""; }
void VkFsr_Jitter(float *jx, float *jy) { *jx = *jy = 0.0f; }
BOOL VkFsr_Dispatch(VkImg *color, VkImg *depth, VkImg *motion, VkImg *react, VkImg *out, float jx, float jy, BOOL reset,
                    float ms) {
    (void)color, (void)depth, (void)motion, (void)react, (void)out, (void)jx, (void)jy, (void)reset, (void)ms;
    return FALSE;
}
void VkFsr_Shutdown(void) {}

#endif
#endif /* RH_VULKAN */
