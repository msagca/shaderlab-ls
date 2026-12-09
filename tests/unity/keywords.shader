// What shaderlab-ls leaves out of the code below is compared with what Unity's preprocessor kept, captured by
// tools/unity-defines for each platform and keywords a capture line names: see README.md next to this file.
//
// capture: d3d11
// capture: d3d11 FOO
// capture: d3d11 BAR BAZ
// capture: d3d11 FOG_LINEAR INSTANCING_ON
// capture: vulkan-android
// capture: vulkan-android FOO INSTANCING_ON
Shader "Tests/Keywords"
{
    SubShader
    {
        Pass
        {
            HLSLPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #pragma multi_compile _ FOO BAR
            #pragma shader_feature BAZ
            #pragma target 4.5 FOO
            #ifdef FOO
            float sls_d_foo;
            #else
            float sls_d_not_foo;
            #endif
            #ifdef BAR
            float sls_d_bar;
            #else
            float sls_d_not_bar;
            #endif
            #ifdef BAZ
            float sls_d_baz;
            #else
            float sls_d_not_baz;
            #endif
            #if SHADER_TARGET >= 45
            float sls_d_foo_target;
            #else
            float sls_d_not_foo_target;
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
            #pragma multi_compile_fog
            #pragma multi_compile_instancing
            #ifdef FOG_LINEAR
            float sls_u_fog_linear;
            #else
            float sls_u_not_fog_linear;
            #endif
            #ifdef INSTANCING_ON
            float sls_u_instancing;
            #else
            float sls_u_not_instancing;
            #endif
            #if SHADER_TARGET >= 35
            float sls_u_instanced_target;
            #else
            float sls_u_not_instanced_target;
            #endif
            float4 vert(float4 position : POSITION) : SV_POSITION { return position; }
            half4 frag() : SV_Target { return 0; }
            ENDHLSL
        }
    }
}
