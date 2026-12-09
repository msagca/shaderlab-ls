// What shaderlab-ls leaves out of the code below is compared with what Unity's preprocessor kept, captured by
// tools/unity-defines for each platform and keywords a capture line names: see README.md next to this file.
// Geometry, hull and domain stages may raise a pass's target.
//
// capture: d3d11
// capture: vulkan-windows
// capture: metal-macos
Shader "Tests/Stages"
{
    SubShader
    {
        Pass
        {
            HLSLPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #pragma target 2.0
            #pragma geometry geom
            #if SHADER_TARGET >= 35
            float sls_d_target35_geometry;
            #else
            float sls_d_not_target35_geometry;
            #endif
            #if SHADER_TARGET >= 40
            float sls_d_target40_geometry;
            #else
            float sls_d_not_target40_geometry;
            #endif
            #if SHADER_TARGET >= 45
            float sls_d_target45_geometry;
            #else
            float sls_d_not_target45_geometry;
            #endif
            #if SHADER_TARGET >= 46
            float sls_d_target46_geometry;
            #else
            float sls_d_not_target46_geometry;
            #endif
            #if SHADER_TARGET >= 50
            float sls_d_target50_geometry;
            #else
            float sls_d_not_target50_geometry;
            #endif
            #ifdef SHADER_AVAILABLE_RANDOMWRITE
            float sls_d_randomwrite_geometry;
            #else
            float sls_d_not_randomwrite_geometry;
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
            #pragma target 2.0
            #pragma hull hull
            #pragma domain domain
            #if SHADER_TARGET >= 35
            float sls_d_target35_tessellation;
            #else
            float sls_d_not_target35_tessellation;
            #endif
            #if SHADER_TARGET >= 40
            float sls_d_target40_tessellation;
            #else
            float sls_d_not_target40_tessellation;
            #endif
            #if SHADER_TARGET >= 45
            float sls_d_target45_tessellation;
            #else
            float sls_d_not_target45_tessellation;
            #endif
            #if SHADER_TARGET >= 46
            float sls_d_target46_tessellation;
            #else
            float sls_d_not_target46_tessellation;
            #endif
            #if SHADER_TARGET >= 50
            float sls_d_target50_tessellation;
            #else
            float sls_d_not_target50_tessellation;
            #endif
            #ifdef SHADER_AVAILABLE_RANDOMWRITE
            float sls_d_randomwrite_tessellation;
            #else
            float sls_d_not_randomwrite_tessellation;
            #endif
            float4 vert(float4 position : POSITION) : SV_POSITION { return position; }
            half4 frag() : SV_Target { return 0; }
            ENDHLSL
        }
    }
}
