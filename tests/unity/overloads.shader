// Which overload a call chooses, as Unity's compiler sees it, against shaderlab-ls's definition and signature help:
// see README.md next to this file. Each overload returns a struct of its own, and each call's result is put in an
// SlsNone, which nothing converts to (FXC converts a struct to one of the same layout), so the compiler's error names the struct of the overload it chose.
//
// compile: d3d11
Shader "Tests/Overloads"
{
    SubShader
    {
        HLSLINCLUDE
        struct SlsNone { float4x4 unused[4]; };
        struct SlsVec1 { float x; };
        struct SlsVec2 { float x; };
        struct SlsVec4 { float x; };
        SlsVec1 vec(float x) { SlsVec1 r; r.x = x; return r; }
        SlsVec2 vec(float2 x) { SlsVec2 r; r.x = x.x; return r; }
        SlsVec4 vec(float4 x) { SlsVec4 r; r.x = x.x; return r; }
        struct SlsInt { float x; };
        struct SlsFloat { float x; };
        struct SlsHalf { float x; };
        struct SlsDouble { float x; };
        SlsInt num(int x) { SlsInt r; r.x = x; return r; }
        SlsFloat num(float x) { SlsFloat r; r.x = x; return r; }
        SlsHalf num(half x) { SlsHalf r; r.x = x; return r; }
        SlsDouble num(double x) { SlsDouble r; r.x = (float)x; return r; }
        struct SlsTwoA { float x; };
        struct SlsTwoB { float x; };
        SlsTwoA two(float a, float2 b) { SlsTwoA r; r.x = a; return r; }
        SlsTwoB two(float2 a, float b) { SlsTwoB r; r.x = b; return r; }
        struct SlsIuInt { float x; };
        struct SlsIuUint { float x; };
        SlsIuInt iu(int x) { SlsIuInt r; r.x = x; return r; }
        SlsIuUint iu(uint x) { SlsIuUint r; r.x = x; return r; }
        struct SlsHfHalf { float x; };
        struct SlsHfFloat { float x; };
        SlsHfHalf hf(half x) { SlsHfHalf r; r.x = x; return r; }
        SlsHfFloat hf(float x) { SlsHfFloat r; r.x = x; return r; }
        struct SlsFdFloat { float x; };
        struct SlsFdDouble { float x; };
        SlsFdFloat fd(float x) { SlsFdFloat r; r.x = x; return r; }
        SlsFdDouble fd(double x) { SlsFdDouble r; r.x = (float)x; return r; }
        struct SlsSpVec { float x; };
        struct SlsSpInt { float x; };
        SlsSpVec sp(float2 x) { SlsSpVec r; r.x = x.x; return r; }
        SlsSpInt sp(int x) { SlsSpInt r; r.x = x; return r; }
        struct SlsTrFloat { float x; };
        struct SlsTrHalf2 { float x; };
        SlsTrFloat tr(float x) { SlsTrFloat r; r.x = x; return r; }
        SlsTrHalf2 tr(half2 x) { SlsTrHalf2 r; r.x = x.x; return r; }
        void vecCases(float f, float2 f2, float3 f3, float4 f4, float4x4 m)
        {
            SlsNone sls_o_vec_float = vec(f);
            SlsNone sls_o_vec_float2 = vec(f2);
            SlsNone sls_o_vec_float3 = vec(f3);
            SlsNone sls_o_vec_int_literal = vec(1);
            SlsNone sls_o_vec_swizzle = vec(f4.xy);
            SlsNone sls_o_vec_constructor = vec(float4(f2, 0, 1));
            SlsNone sls_o_vec_normalize = vec(normalize(f3));
            SlsNone sls_o_vec_dot = vec(dot(f2, f2));
            SlsNone sls_o_vec_lerp = vec(lerp(f2, f2, 0.5));
            SlsNone sls_o_vec_scaled = vec(f2 * 2);
            SlsNone sls_o_vec_plus_scalar = vec(f2 + f);
            SlsNone sls_o_vec_matrix_row = vec(m[0]);
        }
        void numCases(int i, uint u, float f, half h, bool b)
        {
            SlsNone sls_o_num_int_literal = num(1);
            SlsNone sls_o_num_float_literal = num(1.0);
            SlsNone sls_o_num_f_literal = num(1.0f);
            SlsNone sls_o_num_h_literal = num(1.0h);
            SlsNone sls_o_num_l_literal = num(1.0l);
            SlsNone sls_o_num_uint_literal = num(1u);
            SlsNone sls_o_num_int = num(i);
            SlsNone sls_o_num_uint = num(u);
            SlsNone sls_o_num_float = num(f);
            SlsNone sls_o_num_half = num(h);
            SlsNone sls_o_num_bool = num(b);
        }
        void moreCases(int i, uint u, float f, half h, double d, float2 f2, bool b)
        {
            SlsNone sls_o_iu_int_literal = iu(1);
            SlsNone sls_o_iu_float = iu(f);
            SlsNone sls_o_iu_bool = iu(b);
            SlsNone sls_o_hf_int_literal = hf(1);
            SlsNone sls_o_hf_float_literal = hf(1.0);
            SlsNone sls_o_hf_int = hf(i);
            SlsNone sls_o_hf_uint = hf(u);
            SlsNone sls_o_hf_double = hf(d);
            SlsNone sls_o_fd_int = fd(i);
            SlsNone sls_o_fd_half = fd(h);
            SlsNone sls_o_fd_float_literal = fd(1.0);
            SlsNone sls_o_sp_float = sp(f);
            SlsNone sls_o_sp_half = sp(h);
            SlsNone sls_o_sp_int = sp(i);
            SlsNone sls_o_sp_uint = sp(u);
            SlsNone sls_o_sp_float_literal = sp(1.0);
            SlsNone sls_o_tr_float2 = tr(f2);
            SlsNone sls_o_tr_half2 = tr(h.xx);
            SlsNone sls_o_tr_half = tr(h);
        }
        void twoCases(float f, float2 f2)
        {
            SlsNone sls_o_two_first = two(f, f2);
            SlsNone sls_o_two_second = two(f2, f);
            SlsNone sls_o_two_scalars = two(f, f);
        }
        ENDHLSL
        Pass
        {
            HLSLPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            float4 vert(float4 position : POSITION) : SV_POSITION
            {
                vecCases(position.x, position.xy, position.xyz, position, (float4x4)0);
                numCases((int)position.x, (uint)position.y, position.z, (half)position.w, position.x > 0);
                twoCases(position.x, position.xy);
                moreCases((int)position.x, (uint)position.y, position.z, (half)position.w, position.x, position.xy, position.x > 0);
                return position;
            }
            half4 frag() : SV_Target { return 0; }
            ENDHLSL
        }
        Pass
        {
            HLSLPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #pragma use_dxc
            float4 vert(float4 position : POSITION) : SV_POSITION
            {
                vecCases(position.x, position.xy, position.xyz, position, (float4x4)0);
                numCases((int)position.x, (uint)position.y, position.z, (half)position.w, position.x > 0);
                twoCases(position.x, position.xy);
                moreCases((int)position.x, (uint)position.y, position.z, (half)position.w, position.x, position.xy, position.x > 0);
                return position;
            }
            half4 frag() : SV_Target { return 0; }
            ENDHLSL
        }
    }
}
