#version 450
#extension GL_EXT_multiview : enable
#extension GL_GOOGLE_include_directive : require
#ifdef NVXX_W_PLANE
#extension GL_EXT_fragment_shader_barycentric : require
#endif

// The values divided by w with 1/w, across the screen (nvxx.vert), each divided back where it is
// read: perspective-correct, as the card makes them.
layout(location=0) noperspective in vec4 q_diffuse;
layout(location=1) noperspective in vec4 q_specular;
layout(location=2) noperspective in vec4 q_fog;
layout(location=3) noperspective in vec4 q_tex0;
layout(location=4) noperspective in vec4 q_tex1;
layout(location=5) noperspective in vec4 q_tex2;
layout(location=6) noperspective in vec4 q_tex3;
layout(location=7) noperspective in float v_q;
float v_w;
#define v_diffuse (q_diffuse*v_w)
#define v_specular (q_specular*v_w)
// The fog factor between 0 and 1 here, per pixel (nvxx_vertex.glsl nvxx_fog_register).
#define v_fog clamp(q_fog*v_w, 0.0, 1.0)
#define v_tex0 (q_tex0*v_w)
#define v_tex1 (q_tex1*v_w)
#define v_tex2 (q_tex2*v_w)
#define v_tex3 (q_tex3*v_w)
layout(location=8) flat in vec4 v_diffuse_flat;
layout(location=9) flat in vec4 v_specular_flat;
layout(location=10) noperspective in float v_line;
#if defined(NVXX_TARGET_BLEND)||defined(NVXX_READS_TARGET)
layout(location=12) noperspective in vec2 v_snap; // nvxx.vert: a corner moved to a scaled target's edge
#endif
#ifdef NVXX_W_PLANE
// Each of the primitive's vertices' place on the screen (NDC) times w, and w, as the vertex stage made them.
layout(location=11) pervertexEXT in vec3 v_plane[3];
#endif
#ifdef NVXX_TARGET_BLEND
layout(location=0,index=0) out vec4 out_color;
layout(location=0,index=1) out vec4 out_factor;
#else
layout(location=0) out vec4 out_color;
#endif
#ifdef NVXX_READS_TARGET
// Dynamic rendering local read: Metal's framebuffer fetch.
layout(input_attachment_index=0,set=2,binding=0) uniform subpassInput target_pixel;
vec4 target_texel;
#endif

layout(set=0,binding=0) uniform sampler2DArray image0;
layout(set=0,binding=1) uniform sampler2DArray image1;
layout(set=0,binding=2) uniform sampler2DArray image2;
layout(set=0,binding=3) uniform sampler2DArray image3;
layout(set=0,binding=5) uniform sampler3D volume0;
layout(set=0,binding=6) uniform sampler3D volume1;
layout(set=0,binding=7) uniform sampler3D volume2;
layout(set=0,binding=8) uniform sampler3D volume3;
layout(set=0,binding=9) uniform sampler2DArray signed0;
layout(set=0,binding=10) uniform sampler2DArray signed1;
layout(set=0,binding=11) uniform sampler2DArray signed2;
layout(set=0,binding=12) uniform sampler2DArray signed3;

layout(std140,set=0,binding=4) uniform DrawStateBlock { uvec4 state_words[37]; };
uint sw(uint i){return state_words[i>>2u][i&3u];}
uvec4 tex_info(uint s){return state_words[16u+s];}
// MoltenVK's MSL passes a built-in a helper reads as a mutable argument, which its constant view
// index cannot bind to in a pipeline without multiview.
int view_index;
float eye_layer(uint s){return (tex_info(s).z&32u)!=0u?float(view_index):0.0;}
#if defined(NVXX_TARGET_BLEND)||defined(NVXX_READS_TARGET)
layout(std430,set=0,binding=13) buffer FarReads { uint far_reads[]; };
#endif
layout(push_constant) uniform Push {
    vec2 surface_size;
    uint state_index;
    float depth_scale;
    uint vertex_base;
    float depth_bias, clip_min, clip_max, depth_factor;
    uint flags;
    float point_size, line_width;
    uint target_key;
#ifdef NVXX_W_PLANE
    float eye_shift, convergence; // the vertex stage's
    layout(offset = 64) vec2 viewport_size; // past the vertex stage's depth_rcp
#endif
    layout(offset = 80) vec4 edges; // above 1x, the clip's edges (texture_stage)
    float edge_half; // and half a sample at 1x
} pc;

layout(constant_id=0) const uint SPECIALIZED=0u;
layout(constant_id=1) const uint SPEC_CONTROL=0u;layout(constant_id=2) const uint SPEC_FINAL0=0u;
layout(constant_id=3) const uint SPEC_FINAL1=0u;
layout(constant_id=4) const uint SPEC_CI0=0u;layout(constant_id=5) const uint SPEC_CI1=0u;
layout(constant_id=6) const uint SPEC_CI2=0u;layout(constant_id=7) const uint SPEC_CI3=0u;
layout(constant_id=8) const uint SPEC_CI4=0u;layout(constant_id=9) const uint SPEC_CI5=0u;
layout(constant_id=10) const uint SPEC_CI6=0u;layout(constant_id=11) const uint SPEC_CI7=0u;
layout(constant_id=12) const uint SPEC_CO0=0u;layout(constant_id=13) const uint SPEC_CO1=0u;
layout(constant_id=14) const uint SPEC_CO2=0u;layout(constant_id=15) const uint SPEC_CO3=0u;
layout(constant_id=16) const uint SPEC_CO4=0u;layout(constant_id=17) const uint SPEC_CO5=0u;
layout(constant_id=18) const uint SPEC_CO6=0u;layout(constant_id=19) const uint SPEC_CO7=0u;
layout(constant_id=20) const uint SPEC_AI0=0u;layout(constant_id=21) const uint SPEC_AI1=0u;
layout(constant_id=22) const uint SPEC_AI2=0u;layout(constant_id=23) const uint SPEC_AI3=0u;
layout(constant_id=24) const uint SPEC_AI4=0u;layout(constant_id=25) const uint SPEC_AI5=0u;
layout(constant_id=26) const uint SPEC_AI6=0u;layout(constant_id=27) const uint SPEC_AI7=0u;
layout(constant_id=28) const uint SPEC_AO0=0u;layout(constant_id=29) const uint SPEC_AO1=0u;
layout(constant_id=30) const uint SPEC_AO2=0u;layout(constant_id=31) const uint SPEC_AO3=0u;
layout(constant_id=32) const uint SPEC_AO4=0u;layout(constant_id=33) const uint SPEC_AO5=0u;
layout(constant_id=34) const uint SPEC_AO6=0u;layout(constant_id=35) const uint SPEC_AO7=0u;
layout(constant_id=36) const uint SPEC_STAGE_PROGRAM=0u;layout(constant_id=37) const uint SPEC_STAGE_INPUT=0u;
layout(constant_id=38) const uint SPEC_DOT_MAPPING=0u;layout(constant_id=39) const uint SPEC_SHADOW_FUNC=0u;
layout(constant_id=40) const uint SPEC_CLIP_PLANES=0u;layout(constant_id=41) const uint SPEC_KEY_MODES=0u;
layout(constant_id=42) const uint SPEC_ALPHA_TEST=0u;layout(constant_id=43) const uint SPEC_WINDOW_MODE=0u;
// Every pipeline's, for the renderer's life: above 1x, a clip's edges sampled as at 1x (texture_stage), where
// NVxx_renderer::exact_edges asks for it. Left out, the code is not there to cost anything.
layout(constant_id=44) const bool SPEC_EXACT_EDGES=false;
#ifdef NVXX_TRIMMED
#define FRAG_CONST const
#define stage_program() SPEC_STAGE_PROGRAM
#define stage_inputs() SPEC_STAGE_INPUT
#define dot_mappings() SPEC_DOT_MAPPING
#define shadow_function() SPEC_SHADOW_FUNC
#define clip_plane_modes() SPEC_CLIP_PLANES
#define alpha_test() (SPEC_ALPHA_TEST&0x1ffu)
#define window_mode() SPEC_WINDOW_MODE
#else
#define FRAG_CONST
uint stage_program(){return SPECIALIZED!=0u?SPEC_STAGE_PROGRAM:sw(48u+(5));}
uint stage_inputs(){return SPECIALIZED!=0u?SPEC_STAGE_INPUT:sw(48u+(6));}
uint dot_mappings(){return SPECIALIZED!=0u?SPEC_DOT_MAPPING:sw(80u+(0));}
uint shadow_function(){return SPECIALIZED!=0u?SPEC_SHADOW_FUNC:sw(48u+(7))&7u;}
uint clip_plane_modes(){return SPECIALIZED!=0u?SPEC_CLIP_PLANES:sw(80u+(4));}
// ALPHA_TEST_ENABLE and ALPHA_FUNC
uint alpha_test(){
    return SPECIALIZED!=0u?SPEC_ALPHA_TEST&0x1ffu
                          :sw(48u+(8))!=0u?0x100u|(sw(48u+(9))&7u):0u;
}
uint window_mode(){return SPECIALIZED!=0u?SPEC_WINDOW_MODE:sw(112u+(0));}
#endif
// Adreno's compiler, folding the color keys' modes, fails some pipelines and builds others wrong.
uint key_modes(){return SPECIALIZED==1u?SPEC_KEY_MODES:sw(112u+(17));}
// Constants of every pipeline.
#define biased() ((SPEC_ALPHA_TEST&0x200u)!=0u)
#define signed_blend() ((SPEC_ALPHA_TEST&0x400u)!=0u)
#define color_space_convert() ((SPEC_ALPHA_TEST&0x800u)!=0u)
// A stage read through the nearest filter (tex_info bit 24; snapped() says the draw has one): the card picks the texel
// whose coordinate, on its 1/256 grid, it floors to. An interpolation can leave a hair either side of a texel edge the
// grid lands on, and host samplers break a tie at an edge their own ways (NVIDIA's unlike the card's), so the texel is
// chosen here, as the card does, and sampled at its centre, where no sampler meets an edge.
#define snapped() ((SPEC_ALPHA_TEST&0x1000u)!=0u)
#define nearest_stage(ti) (snapped()&&((ti).z&0x1000000u)!=0u)
// A coordinate on a texel's edge picks the texel above the edge (the console's probe); a float interpolation lands a
// hair either side of it, so one within 1/8192 texel under the edge counts as on it. No wider: a title that sets its
// coordinates just under an edge means the texel below (Knights of the Old Republic's text, a 1/8 of the card's
// 1/256 step under).
vec2 nearest_texel(vec2 t){return floor(t+1.0/8192.0)+0.5;}
vec4 ptex(uint s) {
    if(s==0u)return v_tex0;if(s==1u)return v_tex1;
    if(s==2u)return v_tex2;
    // A point sprite's coordinate 3 runs across the point.
    return (pc.flags&8u)!=0u?vec4(gl_PointCoord,1.0,1.0):v_tex3;
}
uint signed_channels(uint s){return (tex_info(s).z>>8)&15u;}
vec4 unpack_argb(uint c);
vec4 add_border(uint s,vec4 c,vec3 uvw,float lod){
    uint axes=sw(140u+(4u+s));
    uvec4 ti=tex_info(s);
    vec3 size=max(vec3(max(ti.x,1u),max(ti.y,1u),float(1u<<((ti.z>>16)&15u)))*exp2(-floor(lod+0.5)),vec3(1.0));
    vec3 x=uvw*size;
    vec3 inside=(axes&4u)!=0u?clamp(min(x+0.5,size)-max(x-0.5,vec3(0.0)),0.0,1.0)
                             :vec3(greaterThanEqual(x,vec3(0.0)))*vec3(lessThan(x,size));
    float w=((axes&1u)!=0u?inside.x:1.0)*((axes&2u)!=0u?inside.y:1.0)*((axes&8u)!=0u?inside.z:1.0);
    return c+unpack_argb(sw(140u+(s)))*(1.0-w);
}
bvec4 channel_mask(uint m){return bvec4((m&1u)!=0u,(m&2u)!=0u,(m&4u)!=0u,(m&8u)!=0u);}
// FILTER's LOD bias on a device whose samplers have none (get_sampler), in 1/256 level, two stages a word.
float lod_bias(uint s){return float(bitfieldExtract(int(sw(112u+(18u+(s>>1u)))),int((s&1u)*16u),16))/256.0;}
vec3 cube_coord(vec3 p) {
    vec3 a=abs(p);float sc,tc,ma;uint face;
    if(a.x>=a.y&&a.x>=a.z){ma=a.x;if(p.x>=0.0){face=0u;sc=-p.z;tc=-p.y;}else{face=1u;sc=p.z;tc=-p.y;}}
    else if(a.y>=a.x&&a.y>=a.z){ma=a.y;if(p.y>=0.0){face=2u;sc=p.x;tc=p.z;}else{face=3u;sc=p.x;tc=-p.z;}}
    else {ma=a.z;if(p.z>=0.0){face=4u;sc=p.x;tc=-p.y;}else{face=5u;sc=-p.x;tc=-p.y;}}
    if(ma<1e-30)return vec3(.5,.5,float(face));
    return vec3((vec2(sc,tc)/ma+1.0)*.5,float(face));
}
// A 2D texture in a cube-map mode (CUBE_MAP, DOT_RFLCT_DIFF, DOT_RFLCT_SPEC(_CONST), DOT_STR_CUBE) is addressed with
// the face's own coordinates divided by the major axis, -1..1 as they are, through the stage's wrap or clamp: +x (-z, y),
// -x (z, y), +y (x, -z), -y (x, z), +z (x, y), -z (-x, y), ties to x, then y; a zero vector reads (0, 0) (console, probe
// v37 tx_cube2d, all 3132 directions under wrap and clamp).
vec2 cube_2d_coord(vec3 p) {
    vec3 a=abs(p);
    if(a.x>=a.y&&a.x>=a.z)return a.x<1e-30?vec2(0.0):vec2(p.x>=0.0?-p.z:p.z,p.y)/a.x;
    if(a.y>=a.z)return vec2(p.x,p.y>=0.0?-p.z:p.z)/a.y;
    return vec2(p.z>=0.0?p.x:-p.x,p.y)/a.z;
}
float sign3(float x){x*=255.0;return x>=128.0?(x-256.0)/127.0:x/127.0;}
// A dot-product stage's input texel, expanded per SET_DOT_RGBMAPPING: 0 as is, 1 Direct3D's
// (x-128)/127, 2 OpenGL's signed bytes as (2x+1)/255, 3 NVIDIA's signed bytes as x/127. The HILO
// mappings (4-7) read the texel's word as two 16-bit values, HI its upper half, alpha and red, and
// LO its lower, green and blue: 4 as unsigned fractions with a third component of 1; 5-7 as signed
// ones, Direct3D's, OpenGL's and NVIDIA's as 1-3 for bytes, on the unit hemisphere, the third
// sqrt(1 - HI^2 - LO^2).
float sign1(float x){x*=255.0;return (x-128.0)/127.0;}
float sign2(float x){x*=255.0;return x>=128.0?(x-255.5)/127.5:(x+0.5)/127.5;}
// A Y16 texel (32h swizzled, 35h linear: one 16-bit word, the zeta read as Y16 among them) enters a dot product as the
// bytes A = R = FFh, G = the word's high byte and B its low one, so a constant x term carries an offset and the y and z
// terms the depth (Midtown Madness 3's headlight cones, light offset x 1 + ray x depth, and its fog row).
vec4 dot_texel(vec4 c,uint s){
    uint f=tex_info(s).w;
    if(f!=0x32u&&f!=0x35u)return c;
    uint w=uint(round(clamp(c.r,0.0,1.0)*65535.0));
    return vec4(1.0,float(w>>8u)/255.0,float(w&255u)/255.0,1.0);
}
vec3 dot_input(vec4 c,uint mapping){
    if(mapping==1u)return vec3(sign1(c.r),sign1(c.g),sign1(c.b));
    if(mapping==2u)return vec3(sign2(c.r),sign2(c.g),sign2(c.b));
    if(mapping==3u)return vec3(sign3(c.r),sign3(c.g),sign3(c.b));
    if(mapping>=4u&&mapping<=7u){
        uvec4 b=uvec4(round(clamp(c,0.0,1.0)*255.0));
        vec2 hl=vec2(float(b.a<<8|b.r),float(b.g<<8|b.b));
        if(mapping==4u)return vec3(hl/65535.0,1.0);
        if(mapping==5u)hl=(hl-32768.0)/32767.0;
        else if(mapping==6u)hl=vec2(hl.x>=32768.0?(hl.x-65535.5)/32767.5:(hl.x+0.5)/32767.5,
                                    hl.y>=32768.0?(hl.y-65535.5)/32767.5:(hl.y+0.5)/32767.5);
        else hl=vec2(hl.x>=32768.0?hl.x-65536.0:hl.x,hl.y>=32768.0?hl.y-65536.0:hl.y)/32767.0;
        hl=clamp(hl,-1.0,1.0);
        return vec3(hl,sqrt(max(0.0,1.0-dot(hl,hl))));
    }
    return c.rgb;
}

vec4 unpack_argb(uint c){return vec4(float((c>>16)&255u),float((c>>8)&255u),float(c&255u),float((c>>24)&255u))/255.0;}
// The registers as Kelvin numbers them 0-15: zero, the two constants, fog, the two vertex colours,
// two unused, the four texels, spare 0 and 1, then the spare-plus-secondary sum and the E*F product.
vec4 reg_c0,reg_c1,reg_v0,reg_v1,reg_t0,reg_t1,reg_t2,reg_t3,reg_r0,reg_r1,reg_sum,reg_ef;
float shader_float(uint i){return uintBitsToFloat(sw(80u+(i)));}
// Each stage's input stage: stage 1 reads stage 0, stages 2 and 3 the stage
// SHADER_OTHER_STAGE_INPUT names.
vec4 t[4];
float dots[4];
vec4 texel(uint i){return i==0u?t[0]:i==1u?t[1]:i==2u?t[2]:t[3];}
void set_texel(uint i,vec4 v){if(i==0u)t[0]=v;else if(i==1u)t[1]=v;else if(i==2u)t[2]=v;else t[3]=v;}
#ifdef NVXX_TRIMMED
#define STAGE_ONLY
#define STAGE_AND
#define PASS_AND
#define STAGE_CONST const
#define STAGE(n) n##_0
#define STAGE_DECLARE const uint s=0u;
#define STAGE_BEFORE 0u
#include "nvxx_stage.glsl"
#undef STAGE
#undef STAGE_DECLARE
#undef STAGE_BEFORE
#define STAGE(n) n##_1
#define STAGE_DECLARE const uint s=1u;
#define STAGE_BEFORE 0u
#include "nvxx_stage.glsl"
#undef STAGE
#undef STAGE_DECLARE
#undef STAGE_BEFORE
#define STAGE(n) n##_2
#define STAGE_DECLARE const uint s=2u;
#define STAGE_BEFORE 1u
#include "nvxx_stage.glsl"
#undef STAGE
#undef STAGE_DECLARE
#undef STAGE_BEFORE
#define STAGE(n) n##_3
#define STAGE_DECLARE const uint s=3u;
#define STAGE_BEFORE 2u
#include "nvxx_stage.glsl"
#else
#define STAGE(n) n
#define STAGE_ONLY uint s
#define STAGE_AND uint s,
#define PASS_AND s,
#define STAGE_DECLARE
#define STAGE_CONST
#define STAGE_BEFORE (s-1u)
#include "nvxx_stage.glsl"
#endif
vec4 signed_bytes(vec4 s){vec4 n=floor(s*255.0+0.5);return n-256.0*step(128.0,n);}

#ifdef NVXX_READS_TARGET
// SET_BLEND_FUNC_SFACTOR and _DFACTOR with GL's values; a factor for alpha takes a colour
// factor's alpha. k is SET_BLEND_COLOR.
vec4 blend_factor(uint f,vec4 s,vec4 d,vec4 k){
    switch(f){
        case 0x0000u:return vec4(0);
        case 0x0300u:return s;case 0x0301u:return vec4(1)-s;
        case 0x0302u:return s.aaaa;case 0x0303u:return vec4(1.0-s.a);
        case 0x0304u:return d.aaaa;case 0x0305u:return vec4(1.0-d.a);
        case 0x0306u:return d;case 0x0307u:return vec4(1)-d;
        case 0x0308u:{float f=min(s.a,1.0-d.a);return vec4(f,f,f,1);}
        case 0x8001u:return k;case 0x8002u:return vec4(1)-k;
        case 0x8003u:return k.aaaa;case 0x8004u:return vec4(1.0-k.a);
        default:return vec4(1);
    }
}
// SET_BLEND_EQUATION: GL's add, subtracts, min and max, and FUNC_REVERSE_SUBTRACT_SIGNED (F005h) and
// FUNC_ADD_SIGNED (F006h), which take the source's bytes as two's complement and no factors.
// SET_COLOR_MASK: blue bit 0, green 8,
// red 16, alpha 24.
vec4 blend_pixel(vec4 s,vec4 d){
    uint control=sw(48u+(12)),mask=sw(48u+(13));
    vec4 b=s;
    if((control>>31)!=0u){
        uint equation=control&0xffffu,factors=sw(48u+(11));
        vec4 k=unpack_argb(sw(48u+(14)));
        if(equation==0x8007u)b=min(s,d);
        else if(equation==0x8008u)b=max(s,d);
        else if(signed_blend()&&equation>=0xf005u)b=clamp(d+(equation==0xf006u?1.0:-1.0)*signed_bytes(s)/255.0,0.0,1.0);
        else {
            vec4 x=s*blend_factor(factors&0xffffu,s,d,k),y=d*blend_factor(factors>>16,s,d,k);
            b=clamp(equation==0x800au?x-y:equation==0x800bu?y-x:x+y,0.0,1.0);
        }
    }
    return mix(b,d,bvec4((mask&0x10000u)==0u,(mask&0x100u)==0u,(mask&1u)==0u,(mask&0x1000000u)==0u));
}
#endif

// The words choose registers through reg() and reg_write_*() (uniform branches: every fragment of a draw
// takes the same way), and mappings arithmetically, with no table (a constant array indexed at run time
// is copied into each invocation): an input's (bits 7:5, m) is clamp(x, lo, hi) * scale + bias, with
// lo 0 but for the signed mappings (6, 7), hi 1 for unsigned invert (1) alone, scale -1 for odd m and 2
// for the expansions (2, 3), and bias -scale times 1 for invert and the expansions or 128/255 for the half
// biases; an output's (bits 5:3 of its word's top half) is a scale of 2 (2, 3), 4 (4) or 1/2 (6) and a
// bias of -128/255 (1) or -256/255 (3): a console's half is 128/255.
vec4 input_mapping(uint m){
    float sign=(m&1u)!=0u?-1.0:1.0,k=m==1u||m==2u||m==3u?1.0:m==4u||m==5u?128.0/255.0:0.0;
    return vec4(m>=6u?-3.0e38:0.0,m==1u?1.0:3.0e38,sign*((m>>1)==1u?2.0:1.0),-sign*k);
}
vec2 output_mapping(uint m){
    return vec2(m==2u||m==3u?2.0:m==4u?4.0:m==6u?0.5:1.0,m==1u?-128.0/255.0:m==3u?-256.0/255.0:0.0);
}
// An input byte, bit 4: the colour portion reads the register's alpha in every channel, the alpha
// portion its alpha, or else its blue.
#ifdef NVXX_TRIMMED
#define LOAD_REG(x,i) if((i)==1u)x=reg_c0;else if((i)==2u)x=reg_c1;else if((i)==3u)x=v_fog;else if((i)==4u)x=reg_v0; \
    else if((i)==5u)x=reg_v1;else if((i)==8u)x=reg_t0;else if((i)==9u)x=reg_t1;else if((i)==10u)x=reg_t2; \
    else if((i)==11u)x=reg_t3;else if((i)==12u)x=reg_r0;else if((i)==13u)x=reg_r1;else if((i)==14u)x=reg_sum; \
    else if((i)==15u)x=reg_ef;else x=vec4(0);
#define WRITE_REG(d,c,q) if((d)==4u)reg_v0.c=q;else if((d)==5u)reg_v1.c=q;else if((d)==8u)reg_t0.c=q; \
    else if((d)==9u)reg_t1.c=q;else if((d)==10u)reg_t2.c=q;else if((d)==11u)reg_t3.c=q; \
    else if((d)==12u)reg_r0.c=q;else if((d)==13u)reg_r1.c=q;
#define WRITE_RGB(d,q) WRITE_REG(d,rgb,q)
#define WRITE_ALPHA(d,q) WRITE_REG(d,a,q)
#else
vec4 reg(uint i){
    switch(i){
        case 1u:return reg_c0;case 2u:return reg_c1;case 3u:return v_fog;case 4u:return reg_v0;case 5u:return reg_v1;
        case 8u:return reg_t0;case 9u:return reg_t1;case 10u:return reg_t2;case 11u:return reg_t3;
        case 12u:return reg_r0;case 13u:return reg_r1;case 14u:return reg_sum;case 15u:return reg_ef;
        default:return vec4(0);
    }
}
void reg_write_rgb(uint d,vec3 q){
    switch(d){
        case 4u:reg_v0.rgb=q;break;case 5u:reg_v1.rgb=q;break;case 8u:reg_t0.rgb=q;break;case 9u:reg_t1.rgb=q;break;
        case 10u:reg_t2.rgb=q;break;case 11u:reg_t3.rgb=q;break;case 12u:reg_r0.rgb=q;break;case 13u:reg_r1.rgb=q;break;
    }
}
void reg_write_alpha(uint d,float q){
    switch(d){
        case 4u:reg_v0.a=q;break;case 5u:reg_v1.a=q;break;case 8u:reg_t0.a=q;break;case 9u:reg_t1.a=q;break;
        case 10u:reg_t2.a=q;break;case 11u:reg_t3.a=q;break;case 12u:reg_r0.a=q;break;case 13u:reg_r1.a=q;break;
    }
}
#define LOAD_REG(x,i) x=reg(i);
#define WRITE_RGB(d,q) reg_write_rgb(d,q);
#define WRITE_ALPHA(d,q) reg_write_alpha(d,q);
#endif
vec4 colour_input(vec4 x,uint code){
    x=(code&0x10u)!=0u?x.aaaa:x;
    vec4 m=input_mapping((code>>5)&7u);
    return clamp(x,m.x,m.y)*m.z+m.w;
}
float alpha_input(vec4 x,uint code){
    vec4 m=input_mapping((code>>5)&7u);
    return clamp((code&0x10u)!=0u?x.a:x.b,m.x,m.y)*m.z+m.w;
}
#ifdef NVXX_TRIMMED
#define COMBINER_PARAMETERS
#define COMBINER combiner_stage_0
#define COMBINER_DECLARE const uint stage=0u,control=SPEC_CONTROL,ci=SPEC_CI0,co=SPEC_CO0,ai=SPEC_AI0,ao=SPEC_AO0;
#include "nvxx_combiner.glsl"
#undef COMBINER
#undef COMBINER_DECLARE
#define COMBINER combiner_stage_1
#define COMBINER_DECLARE const uint stage=1u,control=SPEC_CONTROL,ci=SPEC_CI1,co=SPEC_CO1,ai=SPEC_AI1,ao=SPEC_AO1;
#include "nvxx_combiner.glsl"
#undef COMBINER
#undef COMBINER_DECLARE
#define COMBINER combiner_stage_2
#define COMBINER_DECLARE const uint stage=2u,control=SPEC_CONTROL,ci=SPEC_CI2,co=SPEC_CO2,ai=SPEC_AI2,ao=SPEC_AO2;
#include "nvxx_combiner.glsl"
#undef COMBINER
#undef COMBINER_DECLARE
#define COMBINER combiner_stage_3
#define COMBINER_DECLARE const uint stage=3u,control=SPEC_CONTROL,ci=SPEC_CI3,co=SPEC_CO3,ai=SPEC_AI3,ao=SPEC_AO3;
#include "nvxx_combiner.glsl"
#undef COMBINER
#undef COMBINER_DECLARE
#define COMBINER combiner_stage_4
#define COMBINER_DECLARE const uint stage=4u,control=SPEC_CONTROL,ci=SPEC_CI4,co=SPEC_CO4,ai=SPEC_AI4,ao=SPEC_AO4;
#include "nvxx_combiner.glsl"
#undef COMBINER
#undef COMBINER_DECLARE
#define COMBINER combiner_stage_5
#define COMBINER_DECLARE const uint stage=5u,control=SPEC_CONTROL,ci=SPEC_CI5,co=SPEC_CO5,ai=SPEC_AI5,ao=SPEC_AO5;
#include "nvxx_combiner.glsl"
#undef COMBINER
#undef COMBINER_DECLARE
#define COMBINER combiner_stage_6
#define COMBINER_DECLARE const uint stage=6u,control=SPEC_CONTROL,ci=SPEC_CI6,co=SPEC_CO6,ai=SPEC_AI6,ao=SPEC_AO6;
#include "nvxx_combiner.glsl"
#undef COMBINER
#undef COMBINER_DECLARE
#define COMBINER combiner_stage_7
#define COMBINER_DECLARE const uint stage=7u,control=SPEC_CONTROL,ci=SPEC_CI7,co=SPEC_CO7,ai=SPEC_AI7,ao=SPEC_AO7;
#include "nvxx_combiner.glsl"
#undef COMBINER
#undef COMBINER_DECLARE
#else
#define COMBINER combiner_stage
#define COMBINER_PARAMETERS uint stage,uint control,uint ci,uint co,uint ai,uint ao
#define COMBINER_DECLARE
#include "nvxx_combiner.glsl"
#endif
vec4 combine(){
    // SET_SHADE_MODE flat: the colours of the face's provoking vertex.
    bool flat_shaded=(pc.flags&16u)!=0u;
    reg_v0=flat_shaded?v_diffuse_flat:v_diffuse;reg_v1=flat_shaded?v_specular_flat:v_specular;
    reg_t0=t[0];reg_t1=t[1];reg_t2=t[2];reg_t3=t[3];
    reg_r0=vec4(0,0,0,((stage_program()&31u)!=0u)?t[0].a:1.0);reg_r1=vec4(0);
#ifdef NVXX_TRIMMED
    const uint nstage=SPEC_CONTROL&255u,f0=SPEC_FINAL0,f1=SPEC_FINAL1;
    if(nstage>0u)combiner_stage_0();
    if(nstage>1u)combiner_stage_1();
    if(nstage>2u)combiner_stage_2();
    if(nstage>3u)combiner_stage_3();
    if(nstage>4u)combiner_stage_4();
    if(nstage>5u)combiner_stage_5();
    if(nstage>6u)combiner_stage_6();
    if(nstage>7u)combiner_stage_7();
#else
    uint control=SPECIALIZED!=0u?SPEC_CONTROL:sw(48u),nstage=min(control&255u,8u);
    if(SPECIALIZED!=0u){
        if(nstage>0u)combiner_stage(0u,control,SPEC_CI0,SPEC_CO0,SPEC_AI0,SPEC_AO0);
        if(nstage>1u)combiner_stage(1u,control,SPEC_CI1,SPEC_CO1,SPEC_AI1,SPEC_AO1);
        if(nstage>2u)combiner_stage(2u,control,SPEC_CI2,SPEC_CO2,SPEC_AI2,SPEC_AO2);
        if(nstage>3u)combiner_stage(3u,control,SPEC_CI3,SPEC_CO3,SPEC_AI3,SPEC_AO3);
        if(nstage>4u)combiner_stage(4u,control,SPEC_CI4,SPEC_CO4,SPEC_AI4,SPEC_AO4);
        if(nstage>5u)combiner_stage(5u,control,SPEC_CI5,SPEC_CO5,SPEC_AI5,SPEC_AO5);
        if(nstage>6u)combiner_stage(6u,control,SPEC_CI6,SPEC_CO6,SPEC_AI6,SPEC_AO6);
        if(nstage>7u)combiner_stage(7u,control,SPEC_CI7,SPEC_CO7,SPEC_AI7,SPEC_AO7);
    } else {
        for(uint stage=0u;stage<nstage;++stage)
            combiner_stage(stage,control,sw(stage),sw(8u+stage),sw(16u+stage),sw(24u+stage));
    }
    uint f0=SPECIALIZED!=0u?SPEC_FINAL0:sw(49u),f1=SPECIALIZED!=0u?SPEC_FINAL1:sw(50u);
#endif
    // Both words 0 make every input register 0: a console draws 0, alpha 0 too.
    vec4 color=vec4(0);
    if(f0!=0u||f1!=0u){
        vec4 sum=((f1&0x40u)!=0u?vec4(1)-reg_v1:reg_v1)+((f1&0x20u)!=0u?vec4(1)-reg_r0:reg_r0);
        reg_sum=(f1&0x80u)!=0u?clamp(sum,0.0,1.0):sum;
        reg_c0=unpack_argb(sw(51u));reg_c1=unpack_argb(sw(52u));reg_ef=vec4(0);
        // E and F (bits 31:16 of the second word), whose product A-D read as register 15.
        vec4 e,f;
        LOAD_REG(e,(f1>>24)&15u) e=colour_input(e,f1>>24);
        LOAD_REG(f,(f1>>16)&15u) f=colour_input(f,(f1>>16)&255u);
        reg_ef=e*f;
        vec4 a,b,c,d,x;
        LOAD_REG(a,(f0>>24)&15u) a=colour_input(a,f0>>24);
        LOAD_REG(b,(f0>>16)&15u) b=colour_input(b,(f0>>16)&255u);
        LOAD_REG(c,(f0>>8)&15u) c=colour_input(c,(f0>>8)&255u);
        LOAD_REG(d,f0&15u) d=colour_input(d,f0&255u);
        color.rgb=d.rgb+c.rgb*(1.0-a.rgb)+b.rgb*a.rgb;
        LOAD_REG(x,(f1>>8)&15u) color.a=alpha_input(x,(f1>>8)&255u);
    }
    return color;
}

#ifdef NVXX_W_PLANE
// A triangle's w at the pixel: where the pixel's ray, (x w, y w, w) for its NDC x and y, meets the plane
// through the triangle's three vertices in (NDC times w, w), exact however the rasteriser clipped the
// triangle. Interpolated across what clipping at the eye's plane left of a triangle, w came out wrong on
// AMD's rasterisers: Riddick's shadow volumes, lying on the floors they shade, fell behind them in
// scattered triangles that moved with the camera. A vertex in (NDC times w, w) is the guest's clip-space
// x, y and w up to a linear map, moderate where NDC and 1/w grow without bound near the eye's plane; a
// plane solved in NDC and 1/w cancelled those and left a dotted patch on AMD's Windows driver. Points,
// lines, faces drawn as lines or points, and triangles edge-on to the eye take the interpolated w.
float pixel_w(){
    if((pc.flags&512u)==0u)return v_w;
    vec3 a=v_plane[0];
    vec3 n=cross(v_plane[1]-a,v_plane[2]-a);
    float across=dot(n,vec3(gl_FragCoord.xy/pc.viewport_size*2.0-1.0,1.0));
    float w=across!=0.0?dot(n,a)/across:0.0;
    return w>0.0?w:v_w;
}
#else
#define pixel_w() v_w
#endif

void main(){
    view_index=gl_ViewIndex;
    v_w=1.0/v_q;
#ifdef NVXX_READS_TARGET
    target_texel=subpassLoad(target_pixel);
#endif
    // The depth against the clip range, SET_CLIP_MIN/MAX: culled outside it or clamped into it. A
    // w-buffer's depth, CONTROL0 Z_PERSPECTIVE: w interpolated with perspective, or from the triangle's
    // plane (pixel_w), with the polygon offset, which the rasteriser applies only to the depth it makes.
#ifdef NVXX_WRITES_DEPTH
    float depth=(pc.flags&4u)!=0u?pixel_w()/pc.depth_scale+pc.depth_bias
                                       :gl_FragCoord.z;
    depth+=pc.depth_factor*max(abs(dFdx(depth)),abs(dFdy(depth)));
    if((pc.flags&2u)!=0u)depth=clamp(depth,pc.clip_min,pc.clip_max);
    gl_FragDepth=depth;
#else
    float depth=gl_FragCoord.z;
#endif
    if((pc.flags&1u)!=0u&&(depth<pc.clip_min||depth>pc.clip_max))discard;
    // Window clipping (SET_WINDOW_CLIP_*): the pixel must lie in one of the eight rectangles (mode
    // 1) or in none of them (2).
    FRAG_CONST uint window=window_mode();
    if(window!=0u){
        uvec2 at=uvec2(gl_FragCoord.xy);bool inside=false;
        for(uint r=0u;r<8u;++r){
            uint h=sw(112u+(1u+r*2u)),v=sw(112u+(2u+r*2u));
            if(at.x>=(h&0xffffu)&&at.x<(h>>16)&&at.y>=(v&0xffffu)&&at.y<(v>>16)){inside=true;break;}
        }
        if(inside==(window==2u))discard;
    }
    t=vec4[4](vec4(0),vec4(0),vec4(0),vec4(0));
    dots=float[4](0.0,0.0,0.0,0.0);
#ifdef NVXX_TRIMMED
    texture_stage_0();texture_stage_1();texture_stage_2();texture_stage_3();
#else
    texture_stage(0u);texture_stage(1u);texture_stage(2u);texture_stage(3u);
#endif
#ifdef NVXX_WRITES_DEPTH
    // DOT_ZW (mode 10, after a DOT_PRODUCT stage) replaces the depth: the stage before's dot product
    // over this one's, z/w, 1 where w is 0, clamped into the buffer's range (Direct3D's texm3x2depth,
    // as documentation: outside it the result is undefined).
    for(uint st=1u;st<4u;++st)if(((stage_program()>>(st*5u))&31u)==10u){
        float w=dots[st];gl_FragDepth=w==0.0?1.0:clamp(dots[st-1u]/w,0.0,1.0);
    }
#endif
    // Alpha kill (TEX_CONTROL0 bit 2) culls the fragment where a stage's texel has no alpha; a colour
    // key (bits 1:0, SET_COLOR_KEY_COLOR) matched under the stage's channels clears the texel's alpha
    // (1), the whole texel (2) or culls the fragment (3).
    if(SPECIALIZED!=1u||SPEC_KEY_MODES!=0u)for(uint st=0u;st<4u;++st){
        uint ctl=(key_modes()>>(st*4u))&7u;
        if((ctl&4u)!=0u&&t[st].a==0.0)discard;
        if((ctl&3u)==0u)continue;
        uvec4 c=uvec4(clamp(t[st],0.0,1.0)*255.0+0.5);
        uint argb=(c.a<<24)|(c.r<<16)|(c.g<<8)|c.b,mask=sw(132u+(4u+st));
        if((argb&mask)!=(sw(132u+(st))&mask))continue;
        if((ctl&3u)==3u)discard;
        if((ctl&3u)==1u)t[st].a=0.0;else t[st]=vec4(0);
    }
#ifdef NVXX_TARGET_BLEND
    uint ds=(pc.flags>>11)&3u;
    {
        vec4 p=ptex(ds);uvec4 ti=tex_info(ds);vec2 size=vec2(max(ti.x,1u),max(ti.y,1u));
        vec2 uv=p.xy/(abs(p.w)>1e-30?p.w:1.0);if((ti.z&1u)!=0u)uv/=size;
        // gl_FragCoord is in the scaled target's pixels; a corner the vertex stage moved to the edge moved the pixel, not what it reads.
        vec2 off=(uv-(gl_FragCoord.xy/((pc.flags&32u)!=0u?2.0*pc.edge_half:1.0)-v_snap)/pc.surface_size)*size;
        if(any(greaterThan(abs(off),vec2(0.25))))atomicOr(far_reads[pc.target_key>>5u],1u<<(pc.target_key&31u));
    }
    set_texel(ds,vec4(0));vec4 k=combine();
    set_texel(ds,vec4(0,0,0,1));vec4 na=combine()-k;
    set_texel(ds,vec4(1,1,1,0));vec4 m=combine()-k;
    vec4 color=vec4((pc.flags&1024u)!=0u?na.rgb:k.rgb,k.a);
    out_factor=clamp(vec4(m.rgb,na.a),0.0,1.0);
#else
    vec4 color=combine();
#endif
    // CONTROL0's COLOR_SPACE_CONVERT: the combiners' Y, Cb and Cr (in red, green, blue) to RGB, BT.601 studio swing in
    // the standard 8.8 coefficients (1.164, 1.596, 0.391, 0.813, 2.018).
    if(color_space_convert()){
        ivec3 b=ivec3(clamp(color.rgb,0.0,1.0)*255.0+0.5);
        int k=298*(b.x-16),d=b.y-128,e=b.z-128;
        color.rgb=vec3(clamp((ivec3(k+409*e,k-100*d-208*e,k+516*d)+128)>>8,0,255))/255.0;
    }
    if((pc.flags&256u)!=0u)color.a*=clamp(0.5*pc.line_width+0.5-abs(v_line),0.0,1.0);
    FRAG_CONST uint alpha_func=alpha_test();
    if(alpha_func!=0u){uint a=uint(clamp(color.a,0.0,1.0)*255.0+.5),r=sw(48u+(10))&255u,f=alpha_func&7u;bool pass=f==0u?false:f==1u?a<r:f==2u?a==r:f==3u?a<=r:f==4u?a>r:f==5u?a!=r:f==6u?a>=r:true;if(!pass)discard;}
#ifdef NVXX_READS_TARGET
    out_color=blend_pixel(clamp(color,0.0,1.0),target_texel);
#else
    out_color=clamp(color,0.0,1.0);
    // The signed blend equations through a blender: the positive bytes, then the negative ones' magnitudes.
    if(signed_blend()&&(pc.flags&0x18000u)!=0u)
        out_color=max((pc.flags&0x8000u)!=0u?signed_bytes(out_color):-signed_bytes(out_color),0.0)/255.0;
#endif
}
