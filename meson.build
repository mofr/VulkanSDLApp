project('VulkanSDLApp', 'cpp', 'c',
        version : '1.0.0',
        default_options : ['cpp_std=c++20', 'warning_level=3', 'werror=true'])

# Define your shaders with their types
shader_list = [
    'shader.vertex.glsl',
    'shader.fragment.glsl',
    'CubemapBackground.vertex.glsl',
    'CubemapBackground.fragment.glsl',
    'FullscreenTriangle.vertex.glsl',
    'Tonemap.fragment.glsl',
    'BloomDownsample.fragment.glsl',
    'BloomUpsample.fragment.glsl',
]

# Empty array to collect compiled shader targets
compiled_shaders = []

# Process each shader in the list
# Mapping of filename patterns to shader stages
shader_stages = {
    '.vertex.glsl': 'vertex',
    '.fragment.glsl': 'fragment',
    '.compute.glsl': 'compute',
    '.geometry.glsl': 'geometry',
    '.tess_control.glsl': 'tesscontrol',
    '.tess_eval.glsl': 'tesseval',
}
foreach shader_file : shader_list
    # Determine shader type from filename
    shader_stage = ''
    foreach suffix, stage : shader_stages
        if shader_file.endswith(suffix)
            shader_stage = stage
            break
        endif
    endforeach
    
    if shader_stage == ''
        error('Could not determine shader stage for: ' + shader_file)
    endif
    output_file = shader_file.replace('.glsl', '.spv')
    compiled_shader = custom_target(
        shader_file,
        input : shader_file,
        output : output_file,
        command : ['glslc', '-fshader-stage=' + shader_stage, '-MD', '-MF', '@DEPFILE@', '@INPUT@', '-o', '@OUTPUT@'],
        depfile : output_file + '.d',
        build_by_default : true,
    )
    compiled_shaders += compiled_shader
endforeach

# Main fragment shader for SSAA: inputs are interpolated at every sample
compiled_shaders += custom_target(
    'shader.fragment.sample',
    input : 'shader.fragment.glsl',
    output : 'shader.fragment.sample.spv',
    command : ['glslc', '-fshader-stage=fragment', '-DSAMPLE_SHADING', '-MD', '-MF', '@DEPFILE@', '@INPUT@', '-o', '@OUTPUT@'],
    depfile : 'shader.fragment.sample.spv.d',
    build_by_default : true,
)

# Tonemapping with MSAA: resolves the samples after tonemapping
compiled_shaders += custom_target(
    'Tonemap.fragment.multisampled',
    input : 'Tonemap.fragment.glsl',
    output : 'Tonemap.fragment.multisampled.spv',
    command : ['glslc', '-fshader-stage=fragment', '-DMULTISAMPLED', '-MD', '-MF', '@DEPFILE@', '@INPUT@', '-o', '@OUTPUT@'],
    depfile : 'Tonemap.fragment.multisampled.spv.d',
    build_by_default : true,
)

shaders_dep = declare_dependency(sources: compiled_shaders)

ProcessAssets  = executable(
        'ProcessAssets',
        [
                'ProcessAssets.cpp',
                'CubemapFunctions.h',
                'SunExtraction.h',
                '3rdparty/CLI11.hpp',
                '3rdparty/tinyexr.h',
                '3rdparty/tinyexr.cc',
                '3rdparty/miniz.c',
                '3rdparty/stb_image.cpp',
                ],
        include_directories: ['3rdparty'],
        dependencies: [
                dependency('ktx'),
                dependency('glm'),
                dependency('threads'),
        ],
)

app = executable(
        'VulkanSDLApp',
        [
                'VulkanSDLApp.cpp',
                'Pipeline.h',
                'CubemapBackgroundPipeline.h',
                'VulkanContext.h',
                'VulkanFunctions.h',
                'ImageFunctions.h',
                'MeshFunctions.h',
                'ObjFile.h',
                'Material.h',
                'Model.h',
                'Environment.h',
                'Camera.h',
                'CameraController.h',
                'OrbitCameraController.h',
                'FlyingCameraController.h',
                'FileFunctions.h',
                'MeshObject.h',
                'Swapchain.h',
                'RenderSurface.h',
                'RenderingConfig.h',
                'UniformBuffer.h',
                'ColorTemperature.h',
                'Tonemapper.h',
                'GpuTimer.h',
                '3rdparty/stb_image.cpp',
                '3rdparty/tiny_obj_loader.cpp',
                '3rdparty/tinyexr.h',
                '3rdparty/tinyexr.cc',
                '3rdparty/miniz.c',
                '3rdparty/imgui.h',
                '3rdparty/imgui.cpp',
                '3rdparty/imgui_draw.cpp',
                '3rdparty/imgui_demo.cpp',
                '3rdparty/imgui_internal.h',
                '3rdparty/imgui_widgets.cpp',
                '3rdparty/imgui_tables.cpp',
                '3rdparty/imconfig.h',
                '3rdparty/imstb_rectpack.h',
                '3rdparty/imstb_truetype.h',
                '3rdparty/imstb_rectpack.h',
                '3rdparty/imgui_impl_sdl3.h',
                '3rdparty/imgui_impl_sdl3.cpp',
                '3rdparty/imgui_impl_vulkan.h',
                '3rdparty/imgui_impl_vulkan.cpp',
        ],
        install : true,
        dependencies: [
                dependency('sdl3'),
                dependency('vulkan'),
                dependency('glm'),
                dependency('ktx'),
                shaders_dep,
        ],
        include_directories: ['3rdparty'],
)
