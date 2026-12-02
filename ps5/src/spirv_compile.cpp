// GLSL -> SPIR-V for the Vulkan renderer (gfx_vulkan.c), with glslang built for the console.
#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" int ps5_spirv_compile(int fragment, const char* src, uint32_t** out_words, size_t* out_count) {
    static bool inited = false;
    if (!inited) { glslang::InitializeProcess(); inited = true; }
    const EShLanguage stage = fragment ? EShLangFragment : EShLangVertex;
    glslang::TShader shader(stage);
    shader.setStrings(&src, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
    if (!shader.parse(GetDefaultResources(), 450, false, msgs)) {
        fprintf(stderr, "[vk] %s shader failed:\n%s\n%s\n", fragment ? "fragment" : "vertex", shader.getInfoLog(), src);
        return 0;
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(msgs)) {
        fprintf(stderr, "[vk] link failed:\n%s\n", program.getInfoLog());
        return 0;
    }
    std::vector<unsigned int> spirv;
    glslang::SpvOptions opt;
    opt.disableOptimizer = false;
    glslang::GlslangToSpv(*program.getIntermediate(stage), spirv, &opt);
    *out_count = spirv.size();
    *out_words = (uint32_t*)malloc(spirv.size() * 4);
    memcpy(*out_words, spirv.data(), spirv.size() * 4);
    return 1;
}
