// shcost <prep blob> [more blobs...]: translate each fragment shader as the runtime does, compile it (shaderc, the
// lighting optimisation level when -O), build a minimal Vulkan pipeline on the real GPU and print the driver's
// statistics (registers, instructions...) for the fragment stage. Offline A/B of translator changes.
#include "shader.h"
#include <shaderc/shaderc.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static VkDevice dev;
static PFN_vkGetPipelineExecutablePropertiesKHR gpep;
static PFN_vkGetPipelineExecutableStatisticsKHR gpes;

typedef struct { uint32_t set, binding, type, count; } Bind;
// descriptor bindings from SPIR-V
static int reflect(const uint32_t *w, size_t n, Bind *out, uint32_t *push) {
    uint32_t bound = w[3];
    uint32_t *set = calloc(bound, 4), *bin = calloc(bound, 4), *op = calloc(bound, 4), *a1 = calloc(bound, 4), *a2 = calloc(bound, 4), *a3 = calloc(bound, 4);
    uint8_t *has = calloc(bound, 1), *block = calloc(bound, 1), *bblock = calloc(bound, 1);
    uint32_t *cval = calloc(bound, 4);
    for (uint32_t i = 0; i < bound; i++) set[i] = ~0u;
    typedef struct { uint32_t id, type, sc; } Var; Var *vars = malloc(sizeof(Var) * bound); int nv = 0;
    for (size_t i = 5; i < n;) {
        uint32_t wc = w[i] >> 16, o = w[i] & 0xFFFF;
        if (!wc) break;
        if (o == 71 && wc >= 4) { uint32_t id = w[i + 1], d = w[i + 2];
            if (d == 34) set[id] = w[i + 3]; if (d == 33) { bin[id] = w[i + 3]; has[id] = 1; } if (d == 2) block[id] = 1; if (d == 3) bblock[id] = 1; }
        else if (o >= 19 && o <= 39) { uint32_t id = w[i + 1]; op[id] = o; if (wc > 2) a1[id] = w[i + 2]; if (wc > 3) a2[id] = w[i + 3]; if (wc > 4) a3[id] = w[i + 4];
            if (o == 25 && wc > 7) { a1[id] = w[i + 3]; /* dim */ a2[id] = w[i + 7]; /* sampled */ } }
        else if (o == 43 && wc >= 4) cval[w[i + 2]] = w[i + 3];  // OpConstant
        else if (o == 59 && wc >= 4) { vars[nv].id = w[i + 2]; vars[nv].type = w[i + 1]; vars[nv].sc = w[i + 3]; nv++; }
        i += wc;
    }
    int m = 0; *push = 0;
    for (int k = 0; k < nv; k++) {
        uint32_t pt = vars[k].type, t = op[pt] == 32 ? a2[pt] : 0;  // OpTypePointer: storage, type
        if (vars[k].sc == 9) { *push = 256; continue; }
        if (!has[vars[k].id] || set[vars[k].id] == ~0u) continue;
        uint32_t cnt = 1;
        while (op[t] == 28 || op[t] == 29) { if (op[t] == 28) cnt *= cval[a2[t]] ? cval[a2[t]] : 1; t = a1[t]; }
        uint32_t ty = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        if (vars[k].sc == 12) ty = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        else if (vars[k].sc == 2) ty = bblock[t] ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        else if (op[t] == 27) { uint32_t im = a1[t]; ty = a1[im] == 5 ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; }
        else if (op[t] == 25) ty = a2[t] == 2 ? (a1[t] == 5 ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                                              : (a1[t] == 5 ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
        else if (op[t] == 26) ty = VK_DESCRIPTOR_TYPE_SAMPLER;
        out[m++] = (Bind){set[vars[k].id], bin[vars[k].id], ty, cnt};
    }
    return m;
}

static uint32_t *compile(const char *src, shaderc_shader_kind kind, int opt, size_t *nw) {
    static shaderc_compiler_t c; if (!c) c = shaderc_compiler_initialize();
    shaderc_compile_options_t o = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    shaderc_compile_options_set_optimization_level(o, opt ? shaderc_optimization_level_performance : shaderc_optimization_level_zero);
    shaderc_compilation_result_t r = shaderc_compile_into_spv(c, src, strlen(src), kind, "s", "main", o);
    shaderc_compile_options_release(o);
    if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success) { fprintf(stderr, "compile: %.400s\n", shaderc_result_get_error_message(r)); return NULL; }
    size_t n = shaderc_result_get_length(r); uint32_t *w = malloc(n); memcpy(w, shaderc_result_get_bytes(r), n); *nw = n / 4;
    shaderc_result_release(r); return w;
}

static VkShaderModule module(const uint32_t *w, size_t nw) {
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, nw * 4, w};
    VkShaderModule m; return vkCreateShaderModule(dev, &ci, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

static void measure(const char *path, int opt) {
    FILE *f = fopen(path, "rb"); if (!f) { printf("%s: no file\n", path); return; }
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc(len); fread(b, 1, len, f); fclose(f);
    unsigned hd[2]; memcpy(hd, b, 8);
    ShaderKey key = {0}; key.glsl = 1; key.vs_out_mask = 0xFFFFFFFFu;
    ShaderInfo *si;
    if (strstr(path, ".glsl")) { si = calloc(1, sizeof *si); si->msl = realloc(b, len + 1); si->msl[len] = 0; si->out_mask = 0xF; }
    else si = maxwell_translate(b + 8, hd[0], STAGE_FRAGMENT, &key);
    if (!si->msl) { printf("%s: translate failed: %s\n", path, si->error); return; }
    {   // SHCOST_SAVE=<file>: the translated GLSL, to read or hand-edit (then measure the .glsl itself)
        const char *sv = getenv("SHCOST_SAVE");
        if (sv && !strstr(path, ".glsl")) { FILE *o = fopen(sv, "w"); if (o) { fputs(si->msl, o); fclose(o); } }
    }
    size_t nf; uint32_t *fs = compile(si->msl, shaderc_fragment_shader, opt, &nf); if (!fs) return;
    static const char *vsrc = "#version 460\nvoid main() { gl_Position = vec4(0.0); }\n";
    size_t nv; uint32_t *vs = compile(vsrc, shaderc_vertex_shader, 0, &nv);
    Bind bd[256]; uint32_t push = 0; int nb = reflect(fs, nf, bd, &push);
    VkDescriptorSetLayout sl[4] = {0}; uint32_t nsets = 0;
    for (int i = 0; i < nb; i++) if (bd[i].set + 1 > nsets) nsets = bd[i].set + 1;
    for (uint32_t s = 0; s < nsets; s++) {
        VkDescriptorSetLayoutBinding lb[256]; uint32_t k = 0;
        for (int i = 0; i < nb; i++) if (bd[i].set == s) lb[k++] = (VkDescriptorSetLayoutBinding){bd[i].binding, bd[i].type, bd[i].count, VK_SHADER_STAGE_ALL, NULL};
        VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, k, lb};
        vkCreateDescriptorSetLayout(dev, &ci, NULL, &sl[s]);
    }
    VkPushConstantRange pr = {VK_SHADER_STAGE_ALL_GRAPHICS, 0, push};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, nsets, sl, push ? 1u : 0u, &pr};
    VkPipelineLayout pl; vkCreatePipelineLayout(dev, &li, NULL, &pl);
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, module(vs, nv), "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, module(fs, nf), "main", NULL}};
    VkFormat fmts[8]; uint32_t ncol = 0;
    for (int rt = 0; rt < 8; rt++) if ((si->out_mask >> (rt * 4)) & 0xF) ncol = rt + 1;
    for (uint32_t i = 0; i < ncol; i++) fmts[i] = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, ncol, fmts, VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport vp = {0, 0, 64, 64, 0, 1}; VkRect2D sc = {{0, 0}, {64, 64}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba[8]; memset(ba, 0, sizeof ba); for (int i = 0; i < 8; i++) ba[i].colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = ncol; cb.pAttachments = ba;
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri, VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR,
        2, st, &vi, &ia, NULL, &vps, &rs, &ms, &ds, &cb, NULL, pl, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
    VkPipeline p;
    if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gi, NULL, &p) != VK_SUCCESS) { printf("%s: pipeline failed\n", path); return; }
    VkPipelineInfoKHR pi = {VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, NULL, p};
    uint32_t ne = 0; gpep(dev, &pi, &ne, NULL);
    VkPipelineExecutablePropertiesKHR ep[8]; for (uint32_t i = 0; i < 8; i++) ep[i] = (VkPipelineExecutablePropertiesKHR){VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR};
    if (ne > 8) ne = 8; gpep(dev, &pi, &ne, ep);
    printf("%s (%zu bytes GLSL)\n", path, strlen(si->msl));
    for (uint32_t e = 0; e < ne; e++) {
        if (!(ep[e].stages & VK_SHADER_STAGE_FRAGMENT_BIT)) continue;
        VkPipelineExecutableInfoKHR ei = {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, NULL, p, e};
        uint32_t ns = 0; gpes(dev, &ei, &ns, NULL);
        VkPipelineExecutableStatisticKHR *s = calloc(ns, sizeof *s); for (uint32_t i = 0; i < ns; i++) s[i].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR;
        gpes(dev, &ei, &ns, s);
        for (uint32_t i = 0; i < ns; i++) {
            printf("  %-28s ", s[i].name);
            switch (s[i].format) { case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: printf("%llu\n", (unsigned long long)s[i].value.u64); break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: printf("%lld\n", (long long)s[i].value.i64); break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR: printf("%.2f\n", s[i].value.f64); break;
                default: printf("%s\n", s[i].value.b32 ? "true" : "false"); }
        }
    }
    vkDestroyPipeline(dev, p, NULL);
}

int main(int argc, char **argv) {
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "shcost", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ic = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    VkInstance inst; if (vkCreateInstance(&ic, NULL, &inst) != VK_SUCCESS) { puts("no instance"); return 1; }
    uint32_t n = 8; VkPhysicalDevice pd[8]; vkEnumeratePhysicalDevices(inst, &n, pd);
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < n; i++) { VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd[i], &pp); if (pp.vendorID == 0x10DE) { gpu = pd[i]; printf("GPU: %s\n", pp.deviceName); } }
    if (!gpu) { puts("no NVIDIA GPU"); return 1; }
    float prio = 1; VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pef = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, NULL, VK_TRUE};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &pef}; f13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13}; f12.shaderFloat16 = VK_FALSE;
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
    vkGetPhysicalDeviceFeatures2(gpu, &f2); f13.dynamicRendering = VK_TRUE; pef.pipelineExecutableInfo = VK_TRUE;
    const char *ext[] = {"VK_KHR_pipeline_executable_properties"};
    VkDeviceCreateInfo dc = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qi, 0, NULL, 1, ext, NULL};
    if (vkCreateDevice(gpu, &dc, NULL, &dev) != VK_SUCCESS) { puts("no device"); return 1; }
    gpep = (PFN_vkGetPipelineExecutablePropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetPipelineExecutablePropertiesKHR");
    gpes = (PFN_vkGetPipelineExecutableStatisticsKHR)vkGetDeviceProcAddr(dev, "vkGetPipelineExecutableStatisticsKHR");
    int opt = 0, a = 1;
    if (a < argc && !strcmp(argv[a], "-O")) { opt = 1; a++; }
    for (; a < argc; a++) measure(argv[a], opt);
    return 0;
}
