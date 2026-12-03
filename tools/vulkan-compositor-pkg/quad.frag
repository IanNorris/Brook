#version 450
// One layer of the packed scene ABI, drawn over a pixel-aligned rectangle.
// The arithmetic is composite.comp's: integer pixel-center scaling and the
// same straight/premultiplied/opacity rounding. By default the shader reads
// the destination pixel as an input attachment and blends exactly (the
// Intel blend unit's UNORM8 rounding differs from composite.comp by one
// step on some translucent pixels). With FIXED_BLEND the pipeline's blend
// state finishes the result instead; see quad_plan.h for the draw kinds.
layout(set=0,binding=0) uniform sampler2D source;
layout(input_attachment_index=0,set=1,binding=0) uniform subpassInput destination;
#ifdef BROOK_QUAD_BLUR
layout(set=2,binding=0) uniform sampler2D backdrop;
#endif
layout(push_constant) uniform Quad {
    ivec4 rect; vec2 invHalf; ivec2 dst; uvec2 dstSize; uvec2 src; uvec2 srcSize; vec2 scale; uint opacity; uint mode;
    ivec4 glassRect; ivec4 atlasRect; uint radius; float rainTime; float rainIntensity;
} q;
layout(location=0) out vec4 color;
const uint STRAIGHT=1u,OPAQUE=2u,OVER_ZERO=4u,FETCH_SAMPLER=8u,FETCH_DIVIDE=16u,READ_DESTINATION=32u;
uint scale8(uint x,uint f){return (x*f+127u)/255u;}
uvec4 scale8(uvec4 x,uint f){return (x*f+127u)/255u;}
#ifdef BROOK_QUAD_BLUR
const vec2 atlasSize=vec2(1024.0,1024.0); // QUAD_BACKDROP_WIDTH/HEIGHT >> QUAD_BACKDROP_FINAL
// The tile's blurred backdrop (quad_backdrop.h): glassRect is its capture
// rectangle, atlasRect that rectangle's texels in the sampled mip and
// radius the desktop pixels per texel. One bilinear tap, clamped to the tile.
// Without rain the bound view holds that mip alone (lod 0); with rain it
// holds mips 0..QUAD_BACKDROP_FINAL and the blurred mip is lod 1.
vec4 glass_backdrop() {
    const vec2 at=vec2(q.atlasRect.xy)+(gl_FragCoord.xy-vec2(q.glassRect.xy))/float(q.radius);
    return textureLod(backdrop,clamp(at,vec2(q.atlasRect.xy)+0.5,vec2(q.atlasRect.zw)-0.5)/atlasSize,q.rainIntensity>0.0?1.0:0.0);
}

// ---- Rain on glass (rainIntensity > 0 only; quad_pass.c glass_rain.h) ----
// Water on the outside of a frosted pane seen from a dim room. Three kinds
// of static drop: a faint mist of micro-beads, the main beads (long-tailed
// sizes, slightly irregular, flattened and bottom-heavy) and a few large
// drops; and drops that slide down in eased two-second strides with a short
// tail, leaving a thin cleared streak and a few tiny beads, and absorbing
// the beads they run over. Each drop is a small clear lens: it removes most
// of the glass tint and shows the sharp capture (atlas mip 0), flipped and
// minified about its centre, with a thin dark rim (heavier below) and a
// soft highlight at the upper left. Rain changes only the glass part of a
// pixel: content drawn over the tint in the same layer keeps its weight.
// Positions are desktop pixels (one sheet behind every glass surface);
// every timed pattern divides 256 s (the renderer wraps rainTime there).
vec4 source_at(uvec2 u);
struct RainHit { vec2 d; float l; vec2 c; float r; float cov; float clear; float shade; };
// d: offset in the drop's own frame (highlight, lower rim); l: shaped distance (edge at 1).

// Mixing hash of a lattice key: four 8-bit uniforms in [0,1).
vec4 rain_rand(uvec3 k){
    uint h=k.x*0x8da6b343u+(k.y*0xd8163841u^k.z*0xcb1ab31fu);
    h^=h>>15;h*=0x2c1b3c6du;h^=h>>12;h*=0x297a2d39u;h^=h>>15;h*=0x6b43a9b5u;h^=h>>16;
    return (vec4(h&255u,(h>>8)&255u,(h>>16)&255u,h>>24)+0.5)/256.0;
}
uvec3 rain_key(vec2 cell,uint salt){return uvec3(uvec2(ivec2(cell)+ivec2(65536)),salt);}
// Coverage of a unit-radius shape of r pixels at shaped distance l (1 px edge).
float rain_cover(float l,float r){return clamp((1.0-l)*r+0.5,0.0,1.0);}
void rain_take(inout RainHit best,vec2 d,float l,vec2 c,float r,float clear,float shade){
    const float cov=rain_cover(l,r);
    if(cov>0.0 && (best.cov<=0.0 || r>best.r))best=RainHit(d,l,c,r,cov,clear,shade);
}

// One slider lane (a column of width lane): a 32-second cycle per column
// from its own phase. The drop lands, rests, takes up to eight eased
// two-second strides (some are pauses), stops, and dries in place; its
// streak and trail are gone before the cycle ends.
struct Lane { float x0,y0,amp,start,strides,stop,dry,land,speed,cycle,s,since0,present,column,lane; vec2 w,wp; uint salt; };
Lane rain_lane(float px,float lane,float scale,uint salt,float density,float t,float height){
    Lane L;L.salt=salt;L.lane=lane;L.column=floor(px/lane);
    const float phase=rain_rand(rain_key(vec2(L.column,0.0),salt)).x;
    const float life=t/32.0+phase;
    L.cycle=mod(floor(life),8.0);                       // 256 s / 32 s
    L.s=fract(life)*32.0;
    L.since0=t-L.s;                                     // rainTime at the cycle's start
    const vec4 a=rain_rand(rain_key(vec2(L.column,L.cycle),salt+0x3du));
    const vec4 b=rain_rand(rain_key(vec2(L.column,L.cycle),salt+0x95u));
    L.present=smoothstep(a.x,a.x+0.06,density);
    L.land=a.y*6.0;L.start=L.land+1.0+3.0*a.z;L.strides=3.0+floor(5.0*a.w);
    L.stop=L.start+2.0*L.strides;L.dry=L.stop+2.0+2.0*b.x;   // dry + streak fade <= 30 s
    L.speed=(18.0+30.0*b.y)*scale;
    L.y0=(b.z*1.1-0.1)*height;
    L.amp=(2.0+5.0*b.w)*scale;L.x0=(L.column+0.5)*lane;
    L.w=vec2(0.043,0.117)/scale;L.wp=vec2(b.z,b.w)*6.2831853;
    return L;
}
float rain_lane_x(Lane L,float y){return L.x0+L.amp*(sin(y*L.w.x+L.wp.x)+0.5*sin(y*L.w.y+L.wp.y));}
// Travel at cycle time s, and when (cycle time) the drop passed travel `want` (-1: not yet / never).
float rain_lane_travel(Lane L,float s,float want,out float passed){
    float travel=0.0;passed=-1.0;
    for(int i=0;i<8;++i){
        if(float(i)>=L.strides)break;
        const float t0=L.start+2.0*float(i);
        const vec4 k=rain_rand(rain_key(vec2(L.column,L.cycle*8.0+float(i)),L.salt+0xe1u));
        const float stride=k.x<0.3?0.0:(0.5+0.8*k.y)*L.speed*2.0;
        if(passed<0.0 && want>=travel && want<travel+stride)passed=t0+2.0*(want-travel)/stride;
        travel+=stride*smoothstep(t0,t0+2.0,s);
    }
    if(passed>L.s)passed=-1.0;
    return travel;
}
float rain_lane_radius(Lane L,float scale){
    const float b=rain_rand(rain_key(vec2(L.column,L.cycle),L.salt+0x77u)).x;
    return mix(4.0,8.5,b)*scale*L.present;             // 8-17 px wide drops
}
// Has the lane's drop run over a bead at c that landed at rainTime landed?
bool rain_absorbed(Lane L,vec2 c,float br,float landed,float scale){
    if(L.present<=0.0 || floor(c.x/L.lane)!=L.column)return false;
    float passed;rain_lane_travel(L,L.s,c.y-L.y0,passed);
    if(passed<0.0 || L.since0+passed<landed)return false;
    return abs(c.x-rain_lane_x(L,c.y))<rain_lane_radius(L,scale)+br;
}

// Static drops: at most one per cell, centred anywhere in it, with radius
// at most half a cell, so the 2x2 cells nearest the pixel hold every drop
// that can cover it. 64-second lives from each cell's phase: a drop lands,
// rests, and evaporates over the last part of its life.
void rain_bead(inout RainHit best,vec2 p,vec2 g,float cell,uint salt,float density,float rMin,float rMax,float tail,
               float clear,float shade,float t,Lane L,float scale){
    const float phase=rain_rand(rain_key(g,salt)).x;
    const float life=t/64.0+phase;
    const float cycle=mod(floor(life),4.0);             // 256 s / 64 s
    const vec4 a=rain_rand(rain_key(g,salt+0x51u+uint(cycle)*0x1000u));
    const float present=smoothstep(a.x,a.x+0.06,density);
    if(present<=0.0)return;
    const vec4 b=rain_rand(rain_key(g,salt+0xa7u+uint(cycle)*0x1000u));
    const float age=fract(life);
    const float r=mix(rMin,rMax,pow(b.x,tail))*present*smoothstep(0.0,0.006,age)*(1.0-smoothstep(0.55+0.3*b.y,1.0,age));
    if(r<0.45)return;
    const vec2 c=(g+a.zw)*cell;
    vec2 d=(p-c)/r;
    if(dot(d,d)>3.0 || (best.cov>0.0 && r<=best.r))return;
    if(shade>0.0 && rain_absorbed(L,c,r,t-age*64.0,scale))return;
    // Gravity: a round, wider, heavier lower half and a narrower, flatter
    // upper half; 1.15-1.35 times taller than wide, per drop. A faint
    // irregularity (low harmonics of the angle) on the larger kinds.
    if(shade>0.0){
        const float sag=1.3+0.2*b.z;                    // lower half's depth (radii)
        const float cap=1.15+0.2*b.w;                   // upper half's height: (sag+cap)/2.12 = 1.16-1.34
        d.y/=d.y>0.0?sag:cap;
        d.x*=1.03-0.09*clamp(d.y,-1.0,1.0);            // narrower towards the top, continuously
        const vec2 n=d/max(length(d),1e-4);
        d*=1.0+0.05*n.x*(4.0*n.x*n.x-3.0)*(b.w-0.5)*2.0;
    }
    rain_take(best,d,length(d),c,r,clear,shade);
}
void rain_beads(inout RainHit best,vec2 p,float cell,uint salt,float density,float rMin,float rMax,float tail,
                float clear,float shade,float t,Lane L,float scale){
    if(density<=0.0)return;
    const vec2 f=p/cell,g=floor(f),side=vec2(fract(f.x)<0.5?-1.0:1.0,fract(f.y)<0.5?-1.0:1.0);
    for(int i=0;i<4;++i)
        rain_bead(best,p,g+side*vec2(float(i&1),float(i>>1)),cell,salt,density,rMin,rMax,tail,clear,shade,t,L,scale);
}

void rain_slider(inout RainHit best,inout float wake,vec2 p,Lane L,float scale){
    if(L.present<=0.0 || L.s<L.land || L.s>=L.dry+5.0)return;
    float passed;const float want=p.y-L.y0;
    const float y=L.y0+rain_lane_travel(L,L.s,want,passed);
    const float grow=smoothstep(L.land,L.land+0.4,L.s),shrink=1.0-smoothstep(L.stop,L.dry,L.s);
    const float r=rain_lane_radius(L,scale)*grow*shrink;
    if(r>=0.5){
        const vec2 c=vec2(rain_lane_x(L,y),y);
        // A teardrop 1.6-2 times taller than wide: a round lower half and a
        // tail of t radii narrowing to a point up into the streak.
        const float tl=2.2+0.8*rain_rand(rain_key(vec2(L.column,L.cycle),L.salt+0x77u)).y;
        vec2 d=(p-c)/r;
        if(d.y<0.0){
            const float u=-d.y/tl,hw=max((1.0-u)*(1.0+0.8*u),1e-3);
            rain_take(best,vec2(d.x/hw,-2.0*u),max(u,abs(d.x)/hw),c,r,0.9,1.0);
        }else rain_take(best,d,length(d),c,r,0.9,1.0);
    }
    // Behind the drop: a thin cleared streak fading over 3-5 s, and a few tiny beads.
    if(passed<0.0 || p.y>y-0.8*r)return;
    const float since=L.s-passed;
    const vec4 e=rain_rand(rain_key(vec2(L.column*64.0+L.cycle,floor(want/(6.0*scale))),L.salt+0x2bu));
    const float fade=L.present*(1.0-smoothstep(0.0,3.0+2.0*e.y,since));
    const float hw=0.32*rain_lane_radius(L,scale)+0.6*scale;
    const float wx=rain_lane_x(L,p.y);
    wake=max(wake,0.6*fade*(1.0-smoothstep(hw-0.8*scale,hw+0.8*scale,abs(p.x-wx))));
    if(e.x>0.28)return;
    const float spacing=6.0*scale,slot=floor(want/spacing);
    const float by=L.y0+(slot+0.25+0.5*e.z)*spacing;
    const vec2 bc=vec2(rain_lane_x(L,by)+(e.w-0.5)*3.0*scale,by);
    const float br=(0.8+0.9*e.z)*scale*L.present*(1.0-smoothstep(1.0,3.0+2.0*e.y,since));
    if(br<0.5)return;
    const vec2 d=(p-bc)/br;
    rain_take(best,d,length(d),bc,br,0.75,0.6);
}

// The plain glass tint around a layer pixel: the nearby texel of lowest
// nonzero alpha (straight colour, alpha). Content is drawn over the tint in
// the same layer, so a pixel of alpha a is content of alpha (a-ta)/(1-ta).
vec4 rain_tint(ivec2 pixel,vec4 own){
    vec4 tint=own;
    const ivec2 o[8]=ivec2[8](ivec2(12,0),ivec2(-12,0),ivec2(0,12),ivec2(0,-12),
                              ivec2(26,9),ivec2(-26,-9),ivec2(9,-26),ivec2(-9,26));
    const ivec2 hi=ivec2(q.dstSize)-1;
    for(int i=0;i<8;++i){
        const vec4 x=source_at(uvec2(clamp(pixel-q.dst+o[i],ivec2(0),hi)));
        if(x.a>0.0 && x.a<tint.a)tint=x;
    }
    return tint;
}

// Content alpha of a layer texel of alpha a over a tint of alpha ta.
float rain_content(float a,float ta){
    return a<=ta+0.5/255.0?0.0:clamp((a-ta)/max(1.0-ta,1.0/255.0),0.0,1.0);
}
// The most content over a drop's disk (centre c, radius r) plus a margin of
// about 3 px, sampled on two rings: a drop that touches text or an icon fades
// as a whole, so the water reads as behind the content and glyph edges never
// cut shapes out of it.
float rain_drop_content(vec2 c,float r,float ta,float scale){
    const ivec2 hi=ivec2(q.dstSize)-1;
    float m=rain_content(source_at(uvec2(clamp(ivec2(c)-q.dst,ivec2(0),hi))).a,ta);
    for(int ring=0;ring<2;++ring){
        const float rr=ring==0?0.55*r:r+3.0*scale;
        for(int i=0;i<8;++i){
            const float a=0.785398*(float(i)+0.5*float(ring));
            const ivec2 at=ivec2(c+rr*vec2(cos(a),sin(a)));
            m=max(m,rain_content(source_at(uvec2(clamp(at-q.dst,ivec2(0),hi))).a,ta));
        }
    }
    return m;
}
vec3 rain_sharp(vec2 at){
    return textureLod(backdrop,clamp(2.0*at,2.0*vec2(q.atlasRect.xy)+0.5,2.0*vec2(q.atlasRect.zw)-0.5)/(2.0*atlasSize),0.0).rgb;
}
// Water seen through: the sharp scene behind, a touch cooler and slightly
// deeper than the frost around it (no white lift, no mud: it stays within
// a small step of the frost's brightness, so the light comes from the glint).
vec3 rain_water(vec3 scene,vec3 G){
    const vec3 w=scene*vec3(0.93,0.97,1.02);
    return clamp(w,G*0.82,G*1.08+0.03);
}
// Shade a glass pixel whose blended colour is c; own is its layer texel.
// Only the glass under the content changes: with content alpha ac, tint
// (rgb, ta) and blurred backdrop B, the pixel is content over
// G = tint*ta + B*(1-ta); the rain replaces G by G' and the pixel becomes
// c + (1-ac)(G' - G), so content keeps exactly its weight.
vec4 glass_rain(vec4 c,vec4 own){
    const float I=clamp(q.rainIntensity,0.0,1.0),t=q.rainTime;
    const float height=2.0/q.invHalf.y,scale=max(1.0,height/1080.0);
    const vec2 p=gl_FragCoord.xy;
    // Density keeps rising to 1: a light shower at 0.3, pouring at 1.
    const Lane L=rain_lane(p.x,80.0*scale,scale,0x101u,pow(clamp((I-0.2)/0.8,0.0,1.0),1.8),t,height);
    RainHit best=RainHit(vec2(0.0),0.0,vec2(0.0),0.0,0.0,0.0,0.0);
    float wake=0.0;
    if(I>0.0)rain_bead(best,p,floor(p/(12.0*scale)),12.0*scale,0x11u,0.6*I,0.5*scale,1.0*scale,1.0,0.22,0.0,t,L,scale); // mist, 1-2 px: own cell only
    rain_beads(best,p,22.0*scale,0x23u,0.95*pow(I,1.8),2.0*scale,6.0*scale,2.4,0.85,1.0,t,L,scale); // 4-12 px
    rain_beads(best,p,64.0*scale,0x37u,0.6*pow(I,2.5),7.0*scale,12.0*scale,1.6,0.9,1.0,t,L,scale);       // 14-24 px
    rain_slider(best,wake,p,L,scale);
    if(best.cov<=0.0 && wake<=0.0)return c;
    const vec4 tint=rain_tint(ivec2(p),own);
    const float ac=rain_content(own.a,tint.a);
    if(ac>=1.0)return c;
    // The water sits behind the content: drops touching text or icons fade
    // out whole (sliding wakes keep only the per-pixel rule).
    const float keep=(1.0-ac)*(best.cov>0.0?1.0-0.85*smoothstep(0.05,0.4,rain_drop_content(best.c,best.r,tint.a,scale)):1.0);
    if(keep<=0.0)return c;
    const vec2 at=vec2(q.atlasRect.xy)+(p-vec2(q.glassRect.xy))/float(q.radius);
    const vec3 B=textureLod(backdrop,clamp(at,vec2(q.atlasRect.xy)+0.5,vec2(q.atlasRect.zw)-0.5)/atlasSize,1.0).rgb;
    const vec3 G=ac>0.0?tint.rgb*tint.a+B*(1.0-tint.a):c.rgb;
    vec3 g=G;
    if(best.cov>0.0){
        // Clear water: what is directly behind, upright, magnified about 1.1x,
        // sharp (mip 0), a touch cooler and lifted; never darker than the frost.
        const vec2 src=best.c+(p-best.c)/1.1;
        // Partly clear: the frost still shows through, so a drop is a soft
        // lens on the glass rather than a hole in it.
        g=mix(g,rain_water(rain_sharp(vec2(q.atlasRect.xy)+(src-vec2(q.glassRect.xy))/float(q.radius)),G),0.8*best.clear*best.cov);
        const float edge=smoothstep(0.8,1.0,best.l)*best.cov*smoothstep(1.5,5.0,best.r);
        g*=1.0-best.shade*edge*(0.10+0.26*clamp(best.d.y,0.0,1.0));         // dark rim, heavier below
        // Specular glint: a small, sharp reflection of the light at the upper
        // left, and a faint caustic crescent just inside the lower right rim.
        const float big=smoothstep(2.5,6.0,best.r);
        const vec2 h=best.d-vec2(-0.32,-0.42);
        g+=vec3(1.0,0.99,0.96)*best.shade*best.cov*big*0.8*exp(-90.0*dot(h,h));
        const float crescent=smoothstep(0.55,0.8,best.l)*(1.0-smoothstep(0.82,0.95,best.l))*
                             clamp(dot(normalize(best.d+1e-4),vec2(0.55,0.83)),0.0,1.0);
        g+=(0.10+0.6*G)*best.shade*best.cov*smoothstep(1.5,4.0,best.r)*0.7*crescent;
    }else g=mix(g,rain_water(rain_sharp(at),G),0.5*wake);
    return vec4(clamp(c.rgb+keep*(g-G),0.0,1.0),c.a);
}
#endif
vec4 source_at(uvec2 u){
    if((q.mode&FETCH_SAMPLER)!=0u)
        return textureLod(source,vec2(q.src)+(vec2(u)+0.5)*q.scale,0.0);
    if((q.mode&FETCH_DIVIDE)!=0u)
        return texelFetch(source,ivec2(q.src+(2u*u+1u)*q.srcSize/(2u*q.dstSize)),0);
    return texelFetch(source,ivec2(q.src+u),0);
}
void main(){
    ivec2 pixel=ivec2(gl_FragCoord.xy);
    vec4 t=source_at(uvec2(pixel-q.dst));
    uvec4 s=uvec4(round(t*255.0));
    if((q.mode&OPAQUE)!=0u)s.a=255u;
    const uint op=q.opacity;
    if((q.mode&READ_DESTINATION)!=0u){
        uvec4 r=s;
#ifdef BROOK_QUAD_BLUR
        const bool glass=s.a!=0u && op!=0u;
#endif
        if(op!=255u || s.a!=255u){
#ifdef BROOK_QUAD_BLUR
            vec4 base=glass?glass_backdrop():subpassLoad(destination);
#else
            vec4 base=subpassLoad(destination);
#endif
            uvec4 d=uvec4(round(base*255.0));
            if((q.mode&STRAIGHT)!=0u){
                uint a=scale8(s.a,op),inv=255u-a;
                r=uvec4((s.rgb*a+d.rgb*inv+127u)/255u,min(255u,a+scale8(d.a,inv)));
            }else{
                uvec4 p=scale8(s,op);
                r=min(uvec4(255u),p+scale8(d,255u-p.a));
            }
        }
        color=vec4(r)/255.0;
#ifdef BROOK_QUAD_BLUR
        if(q.rainIntensity>0.0 && glass && (op!=255u || s.a!=255u))color=glass_rain(color,vec4(s)/255.0);
#endif
    }else if((q.mode&STRAIGHT)!=0u){
        uint a=scale8(s.a,op);
        uvec3 c=(q.mode&OVER_ZERO)!=0u?(s.rgb*a+127u)/255u:s.rgb;
        color=vec4(vec3(c),float(a))/255.0;
    }else color=vec4(scale8(s,op))/255.0;
}
