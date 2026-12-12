vec4 STAGE(fetch_tex)(STAGE_AND vec3 uv) {
    STAGE_DECLARE
    vec4 c;
    uv.z+=eye_layer(s);
    if(biased()){
        float b=lod_bias(s);
        if(s==0u)c=texture(image0,uv,b);else if(s==1u)c=texture(image1,uv,b);
        else if(s==2u)c=texture(image2,uv,b);else c=texture(image3,uv,b);
    }
    else if(s==0u)c=texture(image0,uv);else if(s==1u)c=texture(image1,uv);
    else if(s==2u)c=texture(image2,uv);else c=texture(image3,uv);
    uint m=signed_channels(s);
    if(m!=0u){
        vec4 sc;
        if(biased()){
            float b=lod_bias(s);
            if(s==0u)sc=texture(signed0,uv,b);else if(s==1u)sc=texture(signed1,uv,b);
            else if(s==2u)sc=texture(signed2,uv,b);else sc=texture(signed3,uv,b);
        }
        else if(s==0u)sc=texture(signed0,uv);else if(s==1u)sc=texture(signed1,uv);
        else if(s==2u)sc=texture(signed2,uv);else sc=texture(signed3,uv);
        c=mix(c,sc,channel_mask(m));
    }
    if(sw(140u+(4u+s))!=0u){
        float lod;
        if(s==0u)lod=textureQueryLod(image0,uv.xy).x;else if(s==1u)lod=textureQueryLod(image1,uv.xy).x;
        else if(s==2u)lod=textureQueryLod(image2,uv.xy).x;else lod=textureQueryLod(image3,uv.xy).x;
        c=add_border(s,c,vec3(uv.xy,0.5),biased()?max(lod+lod_bias(s),0.0):lod);
    }
    return c;
}
vec4 STAGE(fetch_volume)(STAGE_AND vec3 c) {
    STAGE_DECLARE
    vec4 v;
    if(biased()){
        float b=lod_bias(s);
        if(s==0u)v=texture(volume0,c,b);else if(s==1u)v=texture(volume1,c,b);
        else if(s==2u)v=texture(volume2,c,b);else v=texture(volume3,c,b);
    }
    else if(s==0u)v=texture(volume0,c);else if(s==1u)v=texture(volume1,c);
    else if(s==2u)v=texture(volume2,c);else v=texture(volume3,c);
    if(sw(140u+(4u+s))!=0u){
        float lod;
        if(s==0u)lod=textureQueryLod(volume0,c).x;else if(s==1u)lod=textureQueryLod(volume1,c).x;
        else if(s==2u)lod=textureQueryLod(volume2,c).x;else lod=textureQueryLod(volume3,c).x;
        v=add_border(s,v,c,biased()?max(lod+lod_bias(s),0.0):lod);
    }
    return v;
}
vec4 STAGE(sample_stage)(STAGE_AND vec2 uv,float layer) { return STAGE(fetch_tex)(PASS_AND vec3(uv,layer)); }
vec4 STAGE(fetch_tex_grad)(STAGE_AND vec3 uv,vec2 dx,vec2 dy) {
    STAGE_DECLARE
    vec4 c;
    uv.z+=eye_layer(s);
    if(biased()){float b=exp2(lod_bias(s));dx*=b;dy*=b;}
    if(s==0u)c=textureGrad(image0,uv,dx,dy);else if(s==1u)c=textureGrad(image1,uv,dx,dy);
    else if(s==2u)c=textureGrad(image2,uv,dx,dy);else c=textureGrad(image3,uv,dx,dy);
    uint m=signed_channels(s);
    if(m!=0u){
        vec4 sc;
        if(s==0u)sc=textureGrad(signed0,uv,dx,dy);else if(s==1u)sc=textureGrad(signed1,uv,dx,dy);
        else if(s==2u)sc=textureGrad(signed2,uv,dx,dy);else sc=textureGrad(signed3,uv,dx,dy);
        c=mix(c,sc,channel_mask(m));
    }
    return c;
}
vec4 STAGE(fetch_cube)(STAGE_AND vec3 p) {
    vec3 a=abs(p),axis_s,axis_t,axis_m;
    if(a.x>=a.y&&a.x>=a.z){
        axis_m=vec3(p.x>=0.0?1.0:-1.0,0,0);axis_s=vec3(0,0,p.x>=0.0?-1.0:1.0);axis_t=vec3(0,-1,0);
    } else if(a.y>=a.x&&a.y>=a.z){
        axis_m=vec3(0,p.y>=0.0?1.0:-1.0,0);axis_s=vec3(1,0,0);axis_t=vec3(0,0,p.y>=0.0?1.0:-1.0);
    } else {
        axis_m=vec3(0,0,p.z>=0.0?1.0:-1.0);axis_s=vec3(p.z>=0.0?1.0:-1.0,0,0);axis_t=vec3(0,-1,0);
    }
    vec3 c=cube_coord(p);
    float ma=dot(axis_m,p);
    if(ma<1e-30)return STAGE(fetch_tex)(PASS_AND c);
    vec2 st=vec2(dot(axis_s,p),dot(axis_t,p));
    vec3 px=dFdx(p),py=dFdy(p);
    vec2 dx=0.5*(vec2(dot(axis_s,px),dot(axis_t,px))*ma-st*dot(axis_m,px))/(ma*ma);
    vec2 dy=0.5*(vec2(dot(axis_s,py),dot(axis_t,py))*ma-st*dot(axis_m,py))/(ma*ma);
    return STAGE(fetch_tex_grad)(PASS_AND c,dx,dy);
}
// The 2x2 depths a bilinear filter at uv weighs, gathered in the image's own grid (a depth rendered at
// render scale has more texels than the console's), and the filter's fractions f between them.
vec4 STAGE(shadow_texels)(STAGE_AND vec2 uv,out vec2 f) {
    STAGE_DECLARE
    ivec3 n=s==0u?textureSize(image0,0):s==1u?textureSize(image1,0):s==2u?textureSize(image2,0):textureSize(image3,0);
    vec2 size=vec2(n.xy),at=uv*size-0.5,corner=floor(at);
    f=at-corner;
    // Gathered at the corner the four share, so the GPU picks these four whatever its sub-texel precision.
    vec3 c=vec3((corner+1.0)/size,eye_layer(s));
    if(s==0u)return textureGather(image0,c);else if(s==1u)return textureGather(image1,c);
    else if(s==2u)return textureGather(image2,c);else return textureGather(image3,c);
}
// Those of shadow_texels' depths, in the format's units, that lie past the edge on a BORDER axis: the border
// color's, whose low 16 or 24 bits are a depth as a texel of the format stores one. Cold Fear's shadow buffers
// set 0000FFFFh, the farthest Y16 depth; read as its red byte, zero, it shadowed all beyond them.
vec4 STAGE(shadow_border)(STAGE_AND vec2 uv,vec4 sampled,uint kind,float most) {
    STAGE_DECLARE
    uint axes=sw(140u+(4u+s));
    ivec3 n=s==0u?textureSize(image0,0):s==1u?textureSize(image1,0):s==2u?textureSize(image2,0):textureSize(image3,0);
    vec2 size=vec2(n.xy),corner=floor(uv*size-0.5);
    // textureGather's order: (0,1) (1,1) (1,0) (0,0) from the corner texel.
    vec4 x=corner.x+vec4(0,1,1,0),y=corner.y+vec4(1,1,0,0);
    vec4 past=max((axes&1u)!=0u?vec4(lessThan(x,vec4(0)))+vec4(greaterThanEqual(x,vec4(size.x))):vec4(0),
                  (axes&2u)!=0u?vec4(lessThan(y,vec4(0)))+vec4(greaterThanEqual(y,vec4(size.y))):vec4(0));
    uint bits=sw(140u+s)&((kind&1u)!=0u?0xffffffu:0xffffu);
    // The float formats' bits as float_zeta's: Z16's 4 bits of exponent from 2^-7; Z24's a single's above 7 zero bits.
    float depth=kind<2u?float(bits):kind==2u?(bits==0u?0.0:uintBitsToFloat((bits<<11u)+0x3c000000u))
                                  :bits>=(floatBitsToUint(1e30)>>7u)?most:uintBitsToFloat(bits<<7u);
    return mix(sampled,vec4(depth),min(past,vec4(1)));
}
void STAGE(texture_stage)(STAGE_ONLY) {
    STAGE_DECLARE
    STAGE_CONST uint mode=(stage_program()>>(s*5u))&31u;
    vec4 p=ptex(s);
    uvec4 ti=tex_info(s);bool linear=(ti.z&1u)!=0u;bool cube=(ti.z&2u)!=0u;
    bool volume=(ti.z&16u)!=0u;
    vec2 size=vec2(max(ti.x,1u),max(ti.y,1u));
    vec2 uv=p.xy/(abs(p.w)>1e-30?p.w:1.0);
    // Above 1x, between a clip edge sample's centre and the edge, a linear texture is sampled as at the centre, where
    // the card takes its one sample, when the texel the filter reaches past it lies beyond what the draw maps at the
    // edge and within the texture: memory the draw never shows. Blinx 2's movie, 640x480 of picture in a 1024x512
    // buffer, bled a line in down the right and along the bottom. Past the texture's own edge its address mode stands
    // in, as at 1x. Only the 2x2 quads that reach the edge pixels' outer halves do the rest, decided from the quad's
    // place so all four of its invocations agree, as the derivatives need. Only where the renderer asks for it: Accurate
    // rendering, or a title that needs it (XBOX::title_quirks::exact_edges).
    vec2 quad=floor(gl_FragCoord.xy*0.5)*2.0;
    if(SPEC_EXACT_EDGES&&linear&&(pc.flags&32u)!=0u&&(any(lessThan(quad,pc.edges.xy+pc.edge_half))||
                                   any(greaterThan(quad+2.0,pc.edges.zw-pc.edge_half)))){
        vec2 f=gl_FragCoord.xy,gx=dFdx(uv),gy=dFdy(uv);
        vec2 e=clamp(f,pc.edges.xy+pc.edge_half,pc.edges.zw-pc.edge_half)-f;
        if(e!=vec2(0)){
            vec2 c=uv+gx*e.x+gy*e.y,d=uv-c;
            vec2 edge=mix(pc.edges.xy,pc.edges.zw,step(0.0,-e))-f;
            vec2 mapped=uv+gx*edge.x+gy*edge.y;
            vec2 past=mix(floor(uv-0.5),floor(uv+0.5),step(0.0,d));
            bvec2 beyond=bvec2(d.x>0.0?past.x>=mapped.x:past.x+1.0<=mapped.x,d.y>0.0?past.y>=mapped.y:past.y+1.0<=mapped.y);
            bvec2 own=bvec2(d.x!=0.0&&beyond.x&&past.x>=0.0&&past.x<size.x,d.y!=0.0&&beyond.y&&past.y>=0.0&&past.y<size.y);
            uv=mix(uv,c,vec2(own));
        }
    }
    if(nearest_stage(ti))uv=nearest_texel(linear?uv:uv*size)/size;
    else if(linear)uv/=size;
    STAGE_CONST uint in_stage=s<2u?0u:((stage_inputs()>>(16u+(s-2u)*4u))&15u);
    vec4 in_texel=vec4(0);
    if(s>0u&&in_stage<s)in_texel=texel(in_stage);
    vec3 dot_in=vec3(0);
    if(s>0u&&mode>=9u&&mode!=15u&&mode!=16u)dot_in=dot_input(dot_texel(in_texel,in_stage),(dot_mappings()>>((s-1u)*4u))&15u);
    if(mode==0u)t[s]=vec4(0,0,0,1);
    else if(mode==1u||mode==2u){
        if((ti.z&4u)!=0u){
            // A shadow map's depth and R/Q compare in the format's units: 24 or 16 bits, or a float
            // format's float depths (the stored depth is a fraction of the format's greatest, zeta_most).
            // The console compares each of the 2x2 texels its MAG filter weighs (the one uv lies in, when
            // nearest) and weights the passes bilinearly, 255 x the sum rounded half up. In the integer
            // formats the depths are whole units and R is floor(R / Q).
            // Chosen, not indexed: a constant array indexed at run time is a decorated variable of the function,
            // which spirv_trim takes as a reason to leave the whole module alone.
            const uint depth_kind=((ti.z>>3u)&1u)|((ti.z>>5u)&2u);
            float depth_max=depth_kind==0u?65535.0:depth_kind==1u?16777215.0:depth_kind==2u?511.9375:1e30;
            bool integer=(ti.z&64u)==0u;
            float q=abs(p.w)>1e-30?p.w:1.0;
            float reference=mode!=2u?0.0:integer?floor(clamp(p.z/q,0.0,depth_max)):clamp(p.z/q,0.0,depth_max);
            vec2 f;
            vec4 sampled=STAGE(shadow_texels)(PASS_AND uv,f);
            sampled*=depth_max;
            // Rounded to the whole unit each texel stores; floor(x+0.5) would carry 2^24-1 to 2^24 in a float.
            if(integer)sampled=round(sampled);
            // A border color the sampler has none for (add_border's): the texels past the edge hold its depth.
            if(sw(140u+(4u+s))!=0u)sampled=STAGE(shadow_border)(PASS_AND uv,sampled,depth_kind,depth_max);
            if((ti.z&128u)==0u)f=step(vec2(0.5),f);
            uint fn=shadow_function();
            vec4 r=vec4(reference);
            bvec4 pass=fn==1u?lessThan(sampled,r):fn==2u?equal(sampled,r):fn==3u?lessThanEqual(sampled,r):
                       fn==4u?greaterThan(sampled,r):fn==5u?notEqual(sampled,r):fn==6u?greaterThanEqual(sampled,r):
                       bvec4(fn==7u);
            // textureGather's order: (0,1) (1,1) (1,0) (0,0) from the corner texel.
            float lit=dot(vec4(pass),vec4((1.0-f.x)*f.y,f.x*f.y,f.x*(1.0-f.y),(1.0-f.x)*(1.0-f.y)));
            t[s]=vec4(floor(lit*255.0+0.5)/255.0);
        }
        // A volume read as PROJECT2D or PROJECT3D: (s, t, r) / q.
        else if(volume)t[s]=STAGE(fetch_volume)(PASS_AND p.xyz/(abs(p.w)>1e-30?p.w:1.0));
        else t[s]=STAGE(sample_stage)(PASS_AND uv,0.0);
    } else if(mode==3u){
        if(cube)t[s]=STAGE(fetch_cube)(PASS_AND p.xyz);
        else t[s]=STAGE(sample_stage)(PASS_AND cube_2d_coord(p.xyz),0.0);
    } else if(mode==4u)t[s]=clamp(p,0.0,1.0); // PASS_THROUGH
    else if(mode==5u){
        // CLIP_PLANE: each coordinate culls the fragment when negative (mode bit clear) or when not
        // (set); the stage's own result is zero.
        uint planes=(clip_plane_modes()>>(s*4u))&15u;
        for(uint c=0u;c<4u;++c){bool culls=((planes>>c)&1u)!=0u?p[c]>=0.0:p[c]<0.0;if(culls)discard;}
        t[s]=vec4(0);
    } else if(mode==6u||mode==7u){
        // BUMPENVMAP: the input texel's (du,dv) through the stage's bump matrix offsets (s,t); the
        // LUMINANCE form then scales the colour by its luminance times SCALE plus OFFSET. The matrix's
        // four entries (1B68h-1B74h) are s's and t's du coefficients, then t's and s's dv coefficients:
        // s' = s + m0 du + m3 dv, t' = t + m1 du + m2 dv.
        uint b=8u+s*6u;
        mat2 bump=mat2(shader_float(b),shader_float(b+1u),shader_float(b+3u),shader_float(b+2u));
        // (du, dv) from the input's blue and green: as signed bytes, unless its filter already read
        // them signed. A volume is offset in s and t, at its r.
        uint in_signed=signed_channels(in_stage);
        float du=(in_signed&4u)!=0u?in_texel.b:sign3(in_texel.b),dv=(in_signed&2u)!=0u?in_texel.g:sign3(in_texel.g);
        vec2 buv=p.xy+bump*vec2(du,dv);
        if(nearest_stage(ti))buv=nearest_texel(linear?buv:buv*size)/size;
        else if(linear)buv/=size;
        if(volume)t[s]=STAGE(fetch_volume)(PASS_AND vec3(buv,p.z));else t[s]=STAGE(sample_stage)(PASS_AND buv,0.0);
        if(mode==7u)t[s].rgb*=in_texel.r*shader_float(b+4u)+shader_float(b+5u);
    } else if(mode==8u)t[s]=vec4(0); // BRDF
    else if(mode==9u&&s>0u){
        // DOT_ST: the previous stage's dot product and this stage's address a 2D texture.
        dots[s]=dot(p.xyz,dot_in);vec2 c=vec2(dots[STAGE_BEFORE],dots[s]);if(nearest_stage(ti))c=nearest_texel(linear?c:c*size)/size;else if(linear)c/=size;
        t[s]=STAGE(sample_stage)(PASS_AND c,0.0);
    } else if(mode==10u){dots[s]=dot(p.xyz,dot_in);t[s]=vec4(0);} // DOT_ZW: the depth
    else if(mode==11u&&s==2u){
        // DOT_RFLCT_DIFF: stage 3's dot product is taken here as well, for the diffuse normal
        // (dot1, dot2, dot3) into a cube map.
        dots[2]=dot(p.xyz,dot_in);
        STAGE_CONST uint in3=(stage_inputs()>>20u)&15u;
        vec3 in3_dot=vec3(0);
        if(in3<2u)in3_dot=dot_input(dot_texel(texel(in3),in3),(dot_mappings()>>8u)&15u);
        float dot3=dot(v_tex3.xyz,in3_dot);
        vec3 n=vec3(dots[1],dots[2],dot3);
        if(cube)t[s]=STAGE(fetch_cube)(PASS_AND n);else t[s]=STAGE(sample_stage)(PASS_AND cube_2d_coord(n),0.0);
    } else if((mode==12u||mode==18u)&&s==3u){
        // DOT_RFLCT_SPEC: the normal (dot1, dot2, dot3) reflects the eye vector, taken from the q
        // coordinates of stages 1-3 or, for the CONST form, SET_EYE_VECTOR; the reflection
        // addresses a cube map.
        dots[3]=dot(p.xyz,dot_in);
        vec3 n=vec3(dots[1],dots[2],dots[3]);
        vec3 e=mode==12u?vec3(v_tex1.w,v_tex2.w,v_tex3.w):vec3(shader_float(1u),shader_float(2u),shader_float(3u));
        float nn=dot(n,n);
        vec3 r=nn>1e-30?2.0*n*dot(n,e)/nn-e:-e;
        if(cube)t[s]=STAGE(fetch_cube)(PASS_AND r);else t[s]=STAGE(sample_stage)(PASS_AND cube_2d_coord(r),0.0);
    } else if((mode==13u||mode==14u)&&s==3u){
        // DOT_STR_3D / DOT_STR_CUBE: (dot1, dot2, dot3) addresses the texture (a volume, or a 2D
        // texture's first two).
        dots[3]=dot(p.xyz,dot_in);
        vec3 c=vec3(dots[1],dots[2],dots[3]);
        if(mode==14u){
            if(cube)t[s]=STAGE(fetch_cube)(PASS_AND c);else t[s]=STAGE(sample_stage)(PASS_AND cube_2d_coord(c),0.0);
        } else if(volume)t[s]=STAGE(fetch_volume)(PASS_AND c);
        else {vec2 c2=c.xy;if(nearest_stage(ti))c2=nearest_texel(linear?c2:c2*size)/size;else if(linear)c2/=size;t[s]=STAGE(sample_stage)(PASS_AND c2,0.0);}
    } else if((mode==15u||mode==16u)&&s>0u){
        // DEPENDENT_AR / DEPENDENT_GB: the input texel's alpha-red or green-blue as coordinates.
        vec2 c=mode==15u?in_texel.ar:in_texel.gb;
        t[s]=STAGE(sample_stage)(PASS_AND c,0.0);
    } else if(mode==17u){dots[s]=dot(p.xyz,dot_in);t[s]=vec4(0);} // DOT_PRODUCT
    else t[s]=STAGE(sample_stage)(PASS_AND uv,0.0);
#ifdef NVXX_READS_TARGET
    if((pc.flags&8192u)!=0u&&s==((pc.flags>>11)&3u)){
        // gl_FragCoord is in the scaled target's pixels; a corner the vertex stage moved to the edge moved the pixel, not what it reads.
        vec2 off=(uv-(gl_FragCoord.xy/((pc.flags&32u)!=0u?2.0*pc.edge_half:1.0)-v_snap)/pc.surface_size)*size;
        if(any(greaterThan(abs(off),vec2(0.25))))atomicOr(far_reads[pc.target_key>>5u],1u<<(pc.target_key&31u));
        t[s]=target_texel;
    }
#endif
}
