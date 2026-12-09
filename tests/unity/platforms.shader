// What shaderlab-ls leaves out of the code below is compared with what Unity's preprocessor kept, captured by
// tools/unity-defines for each platform and keywords a capture line names: see README.md next to this file.
//
// capture: d3d11
// capture: d3d12
// capture: vulkan-windows
// capture: vulkan-android
// capture: glcore-linux
// capture: gles3-android
// capture: gles3-web
// capture: metal-macos
// capture: metal-ios
Shader "Tests/Platforms"
{
    SubShader
    {
        Pass
        {
            HLSLPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #ifdef SHADER_API_D3D11
            float sls_d_shader_api_d3d11_default;
            #else
            float sls_d_not_shader_api_d3d11_default;
            #endif
            #ifdef SHADER_API_DX11
            float sls_d_shader_api_dx11_default;
            #else
            float sls_d_not_shader_api_dx11_default;
            #endif
            #ifdef SHADER_API_DX12
            float sls_d_shader_api_dx12_default;
            #else
            float sls_d_not_shader_api_dx12_default;
            #endif
            #ifdef SHADER_API_VULKAN
            float sls_d_shader_api_vulkan_default;
            #else
            float sls_d_not_shader_api_vulkan_default;
            #endif
            #ifdef SHADER_API_GLES3
            float sls_d_shader_api_gles3_default;
            #else
            float sls_d_not_shader_api_gles3_default;
            #endif
            #ifdef SHADER_API_GLCORE
            float sls_d_shader_api_glcore_default;
            #else
            float sls_d_not_shader_api_glcore_default;
            #endif
            #ifdef SHADER_API_METAL
            float sls_d_shader_api_metal_default;
            #else
            float sls_d_not_shader_api_metal_default;
            #endif
            #ifdef SHADER_API_MOBILE
            float sls_d_shader_api_mobile_default;
            #else
            float sls_d_not_shader_api_mobile_default;
            #endif
            #ifdef SHADER_API_DESKTOP
            float sls_d_shader_api_desktop_default;
            #else
            float sls_d_not_shader_api_desktop_default;
            #endif
            #ifdef SHADER_AVAILABLE_RANDOMWRITE
            float sls_d_shader_available_randomwrite_default;
            #else
            float sls_d_not_shader_available_randomwrite_default;
            #endif
            #ifdef SHADER_AVAILABLE_CUBEARRAY
            float sls_d_shader_available_cubearray_default;
            #else
            float sls_d_not_shader_available_cubearray_default;
            #endif
            #ifdef UNITY_PLATFORM_ANDROID
            float sls_d_unity_platform_android_default;
            #else
            float sls_d_not_unity_platform_android_default;
            #endif
            #ifdef UNITY_INSTANCED_SH
            float sls_d_unity_instanced_sh_default;
            #else
            float sls_d_not_unity_instanced_sh_default;
            #endif
            #if SHADER_TARGET >= 30
            float sls_d_target30_default;
            #else
            float sls_d_not_target30_default;
            #endif
            #if SHADER_TARGET >= 35
            float sls_d_target35_default;
            #else
            float sls_d_not_target35_default;
            #endif
            #if SHADER_TARGET >= 40
            float sls_d_target40_default;
            #else
            float sls_d_not_target40_default;
            #endif
            #if SHADER_TARGET >= 45
            float sls_d_target45_default;
            #else
            float sls_d_not_target45_default;
            #endif
            #if SHADER_TARGET >= 46
            float sls_d_target46_default;
            #else
            float sls_d_not_target46_default;
            #endif
            #if SHADER_TARGET >= 50
            float sls_d_target50_default;
            #else
            float sls_d_not_target50_default;
            #endif
            #if defined(SHADER_API_MOBILE) && defined(SHADER_API_VULKAN)
            float sls_d_mobile_vulkan_default;
            #else
            float sls_d_not_mobile_vulkan_default;
            #endif
            #if UNITY_VERSION >= 600000
            float sls_d_unity6_default;
            #else
            float sls_d_not_unity6_default;
            #endif
            #ifdef UNITY_COLORSPACE_GAMMA
            float sls_u_gamma_default;
            #else
            float sls_u_not_gamma_default;
            #endif
            #ifdef SHADER_STAGE_VERTEX
            float sls_u_vertex_stage_default;
            #else
            float sls_u_not_vertex_stage_default;
            #endif
            float4 vert(float4 position : POSITION) : SV_POSITION { return position; }
            half4 frag() : SV_Target { return 0; }
            ENDHLSL
        }
        Pass
        {
            HLSLPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #pragma target 3.5
            #ifdef SHADER_API_D3D11
            float sls_d_shader_api_d3d11_t35;
            #else
            float sls_d_not_shader_api_d3d11_t35;
            #endif
            #ifdef SHADER_API_DX11
            float sls_d_shader_api_dx11_t35;
            #else
            float sls_d_not_shader_api_dx11_t35;
            #endif
            #ifdef SHADER_API_DX12
            float sls_d_shader_api_dx12_t35;
            #else
            float sls_d_not_shader_api_dx12_t35;
            #endif
            #ifdef SHADER_API_VULKAN
            float sls_d_shader_api_vulkan_t35;
            #else
            float sls_d_not_shader_api_vulkan_t35;
            #endif
            #ifdef SHADER_API_GLES3
            float sls_d_shader_api_gles3_t35;
            #else
            float sls_d_not_shader_api_gles3_t35;
            #endif
            #ifdef SHADER_API_GLCORE
            float sls_d_shader_api_glcore_t35;
            #else
            float sls_d_not_shader_api_glcore_t35;
            #endif
            #ifdef SHADER_API_METAL
            float sls_d_shader_api_metal_t35;
            #else
            float sls_d_not_shader_api_metal_t35;
            #endif
            #ifdef SHADER_API_MOBILE
            float sls_d_shader_api_mobile_t35;
            #else
            float sls_d_not_shader_api_mobile_t35;
            #endif
            #ifdef SHADER_API_DESKTOP
            float sls_d_shader_api_desktop_t35;
            #else
            float sls_d_not_shader_api_desktop_t35;
            #endif
            #ifdef SHADER_AVAILABLE_RANDOMWRITE
            float sls_d_shader_available_randomwrite_t35;
            #else
            float sls_d_not_shader_available_randomwrite_t35;
            #endif
            #ifdef SHADER_AVAILABLE_CUBEARRAY
            float sls_d_shader_available_cubearray_t35;
            #else
            float sls_d_not_shader_available_cubearray_t35;
            #endif
            #ifdef UNITY_PLATFORM_ANDROID
            float sls_d_unity_platform_android_t35;
            #else
            float sls_d_not_unity_platform_android_t35;
            #endif
            #ifdef UNITY_INSTANCED_SH
            float sls_d_unity_instanced_sh_t35;
            #else
            float sls_d_not_unity_instanced_sh_t35;
            #endif
            #if SHADER_TARGET >= 30
            float sls_d_target30_t35;
            #else
            float sls_d_not_target30_t35;
            #endif
            #if SHADER_TARGET >= 35
            float sls_d_target35_t35;
            #else
            float sls_d_not_target35_t35;
            #endif
            #if SHADER_TARGET >= 40
            float sls_d_target40_t35;
            #else
            float sls_d_not_target40_t35;
            #endif
            #if SHADER_TARGET >= 45
            float sls_d_target45_t35;
            #else
            float sls_d_not_target45_t35;
            #endif
            #if SHADER_TARGET >= 46
            float sls_d_target46_t35;
            #else
            float sls_d_not_target46_t35;
            #endif
            #if SHADER_TARGET >= 50
            float sls_d_target50_t35;
            #else
            float sls_d_not_target50_t35;
            #endif
            #if defined(SHADER_API_MOBILE) && defined(SHADER_API_VULKAN)
            float sls_d_mobile_vulkan_t35;
            #else
            float sls_d_not_mobile_vulkan_t35;
            #endif
            #if UNITY_VERSION >= 600000
            float sls_d_unity6_t35;
            #else
            float sls_d_not_unity6_t35;
            #endif
            #ifdef UNITY_COLORSPACE_GAMMA
            float sls_u_gamma_t35;
            #else
            float sls_u_not_gamma_t35;
            #endif
            #ifdef SHADER_STAGE_VERTEX
            float sls_u_vertex_stage_t35;
            #else
            float sls_u_not_vertex_stage_t35;
            #endif
            float4 vert(float4 position : POSITION) : SV_POSITION { return position; }
            half4 frag() : SV_Target { return 0; }
            ENDHLSL
        }
        Pass
        {
            HLSLPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #pragma target 4.5
            #ifdef SHADER_API_D3D11
            float sls_d_shader_api_d3d11_t45;
            #else
            float sls_d_not_shader_api_d3d11_t45;
            #endif
            #ifdef SHADER_API_DX11
            float sls_d_shader_api_dx11_t45;
            #else
            float sls_d_not_shader_api_dx11_t45;
            #endif
            #ifdef SHADER_API_DX12
            float sls_d_shader_api_dx12_t45;
            #else
            float sls_d_not_shader_api_dx12_t45;
            #endif
            #ifdef SHADER_API_VULKAN
            float sls_d_shader_api_vulkan_t45;
            #else
            float sls_d_not_shader_api_vulkan_t45;
            #endif
            #ifdef SHADER_API_GLES3
            float sls_d_shader_api_gles3_t45;
            #else
            float sls_d_not_shader_api_gles3_t45;
            #endif
            #ifdef SHADER_API_GLCORE
            float sls_d_shader_api_glcore_t45;
            #else
            float sls_d_not_shader_api_glcore_t45;
            #endif
            #ifdef SHADER_API_METAL
            float sls_d_shader_api_metal_t45;
            #else
            float sls_d_not_shader_api_metal_t45;
            #endif
            #ifdef SHADER_API_MOBILE
            float sls_d_shader_api_mobile_t45;
            #else
            float sls_d_not_shader_api_mobile_t45;
            #endif
            #ifdef SHADER_API_DESKTOP
            float sls_d_shader_api_desktop_t45;
            #else
            float sls_d_not_shader_api_desktop_t45;
            #endif
            #ifdef SHADER_AVAILABLE_RANDOMWRITE
            float sls_d_shader_available_randomwrite_t45;
            #else
            float sls_d_not_shader_available_randomwrite_t45;
            #endif
            #ifdef SHADER_AVAILABLE_CUBEARRAY
            float sls_d_shader_available_cubearray_t45;
            #else
            float sls_d_not_shader_available_cubearray_t45;
            #endif
            #ifdef UNITY_PLATFORM_ANDROID
            float sls_d_unity_platform_android_t45;
            #else
            float sls_d_not_unity_platform_android_t45;
            #endif
            #ifdef UNITY_INSTANCED_SH
            float sls_d_unity_instanced_sh_t45;
            #else
            float sls_d_not_unity_instanced_sh_t45;
            #endif
            #if SHADER_TARGET >= 30
            float sls_d_target30_t45;
            #else
            float sls_d_not_target30_t45;
            #endif
            #if SHADER_TARGET >= 35
            float sls_d_target35_t45;
            #else
            float sls_d_not_target35_t45;
            #endif
            #if SHADER_TARGET >= 40
            float sls_d_target40_t45;
            #else
            float sls_d_not_target40_t45;
            #endif
            #if SHADER_TARGET >= 45
            float sls_d_target45_t45;
            #else
            float sls_d_not_target45_t45;
            #endif
            #if SHADER_TARGET >= 46
            float sls_d_target46_t45;
            #else
            float sls_d_not_target46_t45;
            #endif
            #if SHADER_TARGET >= 50
            float sls_d_target50_t45;
            #else
            float sls_d_not_target50_t45;
            #endif
            #if defined(SHADER_API_MOBILE) && defined(SHADER_API_VULKAN)
            float sls_d_mobile_vulkan_t45;
            #else
            float sls_d_not_mobile_vulkan_t45;
            #endif
            #if UNITY_VERSION >= 600000
            float sls_d_unity6_t45;
            #else
            float sls_d_not_unity6_t45;
            #endif
            #ifdef UNITY_COLORSPACE_GAMMA
            float sls_u_gamma_t45;
            #else
            float sls_u_not_gamma_t45;
            #endif
            #ifdef SHADER_STAGE_VERTEX
            float sls_u_vertex_stage_t45;
            #else
            float sls_u_not_vertex_stage_t45;
            #endif
            float4 vert(float4 position : POSITION) : SV_POSITION { return position; }
            half4 frag() : SV_Target { return 0; }
            ENDHLSL
        }
        Pass
        {
            HLSLPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #pragma target 5.0
            #ifdef SHADER_API_D3D11
            float sls_d_shader_api_d3d11_t50;
            #else
            float sls_d_not_shader_api_d3d11_t50;
            #endif
            #ifdef SHADER_API_DX11
            float sls_d_shader_api_dx11_t50;
            #else
            float sls_d_not_shader_api_dx11_t50;
            #endif
            #ifdef SHADER_API_DX12
            float sls_d_shader_api_dx12_t50;
            #else
            float sls_d_not_shader_api_dx12_t50;
            #endif
            #ifdef SHADER_API_VULKAN
            float sls_d_shader_api_vulkan_t50;
            #else
            float sls_d_not_shader_api_vulkan_t50;
            #endif
            #ifdef SHADER_API_GLES3
            float sls_d_shader_api_gles3_t50;
            #else
            float sls_d_not_shader_api_gles3_t50;
            #endif
            #ifdef SHADER_API_GLCORE
            float sls_d_shader_api_glcore_t50;
            #else
            float sls_d_not_shader_api_glcore_t50;
            #endif
            #ifdef SHADER_API_METAL
            float sls_d_shader_api_metal_t50;
            #else
            float sls_d_not_shader_api_metal_t50;
            #endif
            #ifdef SHADER_API_MOBILE
            float sls_d_shader_api_mobile_t50;
            #else
            float sls_d_not_shader_api_mobile_t50;
            #endif
            #ifdef SHADER_API_DESKTOP
            float sls_d_shader_api_desktop_t50;
            #else
            float sls_d_not_shader_api_desktop_t50;
            #endif
            #ifdef SHADER_AVAILABLE_RANDOMWRITE
            float sls_d_shader_available_randomwrite_t50;
            #else
            float sls_d_not_shader_available_randomwrite_t50;
            #endif
            #ifdef SHADER_AVAILABLE_CUBEARRAY
            float sls_d_shader_available_cubearray_t50;
            #else
            float sls_d_not_shader_available_cubearray_t50;
            #endif
            #ifdef UNITY_PLATFORM_ANDROID
            float sls_d_unity_platform_android_t50;
            #else
            float sls_d_not_unity_platform_android_t50;
            #endif
            #ifdef UNITY_INSTANCED_SH
            float sls_d_unity_instanced_sh_t50;
            #else
            float sls_d_not_unity_instanced_sh_t50;
            #endif
            #if SHADER_TARGET >= 30
            float sls_d_target30_t50;
            #else
            float sls_d_not_target30_t50;
            #endif
            #if SHADER_TARGET >= 35
            float sls_d_target35_t50;
            #else
            float sls_d_not_target35_t50;
            #endif
            #if SHADER_TARGET >= 40
            float sls_d_target40_t50;
            #else
            float sls_d_not_target40_t50;
            #endif
            #if SHADER_TARGET >= 45
            float sls_d_target45_t50;
            #else
            float sls_d_not_target45_t50;
            #endif
            #if SHADER_TARGET >= 46
            float sls_d_target46_t50;
            #else
            float sls_d_not_target46_t50;
            #endif
            #if SHADER_TARGET >= 50
            float sls_d_target50_t50;
            #else
            float sls_d_not_target50_t50;
            #endif
            #if defined(SHADER_API_MOBILE) && defined(SHADER_API_VULKAN)
            float sls_d_mobile_vulkan_t50;
            #else
            float sls_d_not_mobile_vulkan_t50;
            #endif
            #if UNITY_VERSION >= 600000
            float sls_d_unity6_t50;
            #else
            float sls_d_not_unity6_t50;
            #endif
            #ifdef UNITY_COLORSPACE_GAMMA
            float sls_u_gamma_t50;
            #else
            float sls_u_not_gamma_t50;
            #endif
            #ifdef SHADER_STAGE_VERTEX
            float sls_u_vertex_stage_t50;
            #else
            float sls_u_not_vertex_stage_t50;
            #endif
            float4 vert(float4 position : POSITION) : SV_POSITION { return position; }
            half4 frag() : SV_Target { return 0; }
            ENDHLSL
        }
    }
}
