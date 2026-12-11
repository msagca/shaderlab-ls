// What shaderlab-ls leaves out of the code below is compared with what Unity's preprocessor kept, captured by
// tools/unity-defines for each platform and keywords a capture line names: see README.md next to this file.
// Conditions on macros defined here and in included files, function-like ones included, and on Unity's own defines.
// Unity 6000.6 rejects a variadic macro ("Variadic macros are not supported"), so there is none here.
//
// capture: d3d11
// capture: d3d11 SLS_KW
// capture: vulkan-windows
// capture: metal-macos
Shader "Tests/Macros"
{
    SubShader
    {
        Pass
        {
            HLSLPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #pragma target 3.5
            #pragma multi_compile _ SLS_KW
            #include "macros.hlsl"
            #include "macros.hlsl"
            #include "macros_once.hlsl"
            #include "macros_once.hlsl"
            #ifdef SLS_KW
            #include "macros_keyword.hlsl"
            #endif
            #define AT_LEAST(a, b) ((a) >= (b))
            #define TWICE(x) ((x) * 2)
            #define MY_LEVEL 5
            #if AT_LEAST(MY_LEVEL, 10)
            float sls_d_at_least_10;
            #else
            float sls_d_not_at_least_10;
            #endif
            #if AT_LEAST(TWICE(MY_LEVEL), 10)
            float sls_d_twice_at_least_10;
            #else
            float sls_d_not_twice_at_least_10;
            #endif
            #if AT_LEAST ( MY_LEVEL , 5 )
            float sls_d_spaced_call;
            #else
            float sls_d_not_spaced_call;
            #endif
            #define CHECK AT_LEAST
            #if CHECK(MY_LEVEL, 6)
            float sls_d_through_object_macro;
            #else
            float sls_d_not_through_object_macro;
            #endif
            #define LEVEL_A 1
            #define LEVEL_B 0
            #define CAT(a, b) a##b
            #if CAT(LEVEL_, A)
            float sls_d_pasted_a;
            #else
            float sls_d_not_pasted_a;
            #endif
            #if CAT(LEVEL_, B)
            float sls_d_pasted_b;
            #else
            float sls_d_not_pasted_b;
            #endif
            #if SLS_ABOVE(MY_LEVEL)
            float sls_d_above_included;
            #else
            float sls_d_not_above_included;
            #endif
            #if SLS_ABOVE(SLS_INCLUDED_LEVEL)
            float sls_d_above_itself;
            #else
            float sls_d_not_above_itself;
            #endif
            #if SLS_INCLUDED_PICK(1, 0)
            float sls_d_included_pick;
            #else
            float sls_d_not_included_pick;
            #endif
            #if SLS_NESTED == 2
            float sls_d_nested;
            #else
            float sls_d_not_nested;
            #endif
            #ifdef SLS_ONCE_TWICE
            float sls_d_once_twice;
            #else
            float sls_d_not_once_twice;
            #endif
            #ifdef SLS_KEYWORD_INCLUDED
            float sls_d_keyword_included;
            #else
            float sls_d_not_keyword_included;
            #endif
            #if AT_LEAST(SHADER_TARGET, 35)
            float sls_d_target_at_least_35;
            #else
            float sls_d_not_target_at_least_35;
            #endif
            #if AT_LEAST(SHADER_TARGET, 45)
            float sls_d_target_at_least_45;
            #else
            float sls_d_not_target_at_least_45;
            #endif
            #if defined(AT_LEAST) && !defined(AT_MOST)
            float sls_d_defined_function_macro;
            #else
            float sls_d_not_defined_function_macro;
            #endif
            #if AT_LEAST(MY_LEVEL, 1)
            #define SLS_FEATURE 1
            #endif
            #ifdef SLS_FEATURE
            float sls_d_feature;
            #else
            float sls_d_not_feature;
            #endif
            #undef MY_LEVEL
            #define MY_LEVEL 20
            #if AT_LEAST(MY_LEVEL, 10)
            float sls_d_redefined;
            #else
            float sls_d_not_redefined;
            #endif
            #define SELF (SELF + 1)
            #if SELF
            float sls_u_self;
            #else
            float sls_u_not_self;
            #endif
            float4 vert(float4 position : POSITION) : SV_POSITION { return position; }
            half4 frag() : SV_Target { return 0; }
            ENDHLSL
        }
    }
}
