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
// Water on the outside of a frosted pane seen from a dim room: small beads
// that sit still and slowly evaporate, and a few larger drops that slide
// down in fits and starts, leaving a short trail of tiny beads and a clearer
// wake. Positions are in desktop pixels, so the rain is one sheet behind
// every glass surface. A drop locally clears the frost: it shows the
// sharper capture (atlas mip 0) through a small inverted lens and removes
// most of the glass tint, with a darker upper edge, a bright lower rim and
// a faint highlight. Every timed pattern has a period dividing 256 s (the
// renderer wraps rainTime there), so the wrap is seamless.
struct RainHit { vec2 d; float r; float cov; float clear; };

// Mixing hash of a lattice key: four 8-bit uniforms in [0,1).
vec4 rain_rand(uvec3 k){
    uint h=k.x*0x8da6b343u+(k.y*0xd8163841u^k.z*0xcb1ab31fu);
    h^=h>>15;h*=0x2c1b3c6du;h^=h>>12;h*=0x297a2d39u;h^=h>>15;h*=0x6b43a9b5u;h^=h>>16;
    return (vec4(h&255u,(h>>8)&255u,(h>>16)&255u,h>>24)+0.5)/256.0;
}
uvec3 rain_key(vec2 cell,uint salt){return uvec3(uvec2(ivec2(cell)+ivec2(65536)),salt);}

void rain_take(inout RainHit best,vec2 d,float r,float cov,float clear){
    if(cov>0.0 && (best.cov<=0.0 || r>best.r)){best.d=d;best.r=r;best.cov=cov;best.clear=clear;}
}
// Coverage of a disc of radius r (pixels) at unit offset l, one-pixel edge.
float rain_cover(float l,float r){return clamp((1.0-l)*r+0.5,0.0,1.0);}

// One layer of static beads: at most one per cell, kept clear of the cell
// edges so only the pixel's own cell matters. Each cell lives through
// 64-second cycles from its own phase: a bead lands, rests, then shrinks
// away over the last part of its life; the next cycle lands elsewhere.
void rain_beads(inout RainHit best,vec2 p,float cell,uint salt,float density,float rMin,float rMax,float t){
    const vec2 g=floor(p/cell);
    const float phase=rain_rand(rain_key(g,salt)).x;
    const float life=t/64.0+phase;
    const float cycle=mod(floor(life),4.0);             // 256 s / 64 s
    const vec4 a=rain_rand(rain_key(g,salt+0x51u+uint(cycle)*0x1000u));
    const vec4 b=rain_rand(rain_key(g,salt+0xa7u+uint(cycle)*0x1000u));
    const float age=fract(life);
    const float present=smoothstep(a.x,a.x+0.08,density); // load-driven, so it eases with the smoothed load
    const float r=mix(rMin,rMax,b.x*b.x)*present*smoothstep(0.0,0.006,age)*(1.0-smoothstep(0.5+0.3*b.y,1.0,age));
    if(r<0.5)return;
    const vec2 c=(g+0.5)*cell+(a.zw-0.5)*max(cell-2.0*rMax-2.0,0.0);
    vec2 d=(p-c)/r;
    d.y*=d.y>0.0?0.9:1.08;                              // beads sag a little
    rain_take(best,d,r,rain_cover(length(d),r),0.62);
}

// Vertical lanes of sliding drops. A lane cycle lasts 32 s: the drop lands
// at a random height, rests, slides in two-second strides (each eased in and
// out, some of them pauses), stops, and evaporates in place while its trail
// dries; all of it is done before the cycle ends.
void rain_slider(inout RainHit best,inout float wake,vec2 p,float lane,float scale,uint salt,float density,float t,float height){
    const float column=floor(p.x/lane);
    const float phase=rain_rand(rain_key(vec2(column,0.0),salt)).x;
    const float life=t/32.0+phase;
    const float cycle=mod(floor(life),8.0);             // 256 s / 32 s
    const float s=fract(life)*32.0;
    const vec4 a=rain_rand(rain_key(vec2(column,cycle),salt+0x3du));
    const vec4 b=rain_rand(rain_key(vec2(column,cycle),salt+0x95u));
    const float present=smoothstep(a.x,a.x+0.08,density);
    if(present<=0.0)return;
    const float land=a.y*6.0,start=land+1.0+3.0*a.z,strides=3.0+floor(5.0*a.w);
    const float stop=start+2.0*strides,dry=stop+3.0+2.0*b.x;   // dry <= 28 s
    if(s<land || s>=dry+4.0)return;
    const float speed=(20.0+40.0*b.y)*scale;               // px/s while moving
    const float y0=(b.z*1.1-0.1)*height;
    const float amp=(2.0+4.0*b.w)*scale,x0=(column+0.5)*lane;
    // Travel so far, and when the drop passed the pixel's row (for the wake).
    float travel=0.0,passed=-1.0;const float want=p.y-y0;
    for(int i=0;i<8;++i){
        if(float(i)>=strides)break;
        const float t0=start+2.0*float(i);
        const vec4 k=rain_rand(rain_key(vec2(column,cycle*8.0+float(i)),salt+0xe1u));
        const float stride=k.x<0.3?0.0:(0.5+0.8*k.y)*speed*2.0;
        if(passed<0.0 && want>=travel && want<travel+stride)passed=t0+2.0*(want-travel)/stride;
        travel+=stride*smoothstep(t0,t0+2.0,s);
    }
    const float grow=smoothstep(land,land+0.4,s),shrink=1.0-smoothstep(stop,dry,s);
    const float r=mix(3.0,7.0,b.x)*scale*present*grow*shrink;
    const float y=y0+travel;
    // Gentle sideways wander, a function of height so the path is one line.
    const vec2 w=vec2(0.043,0.117)/scale,wp=vec2(b.z,b.w)*6.2831853;
    const float wx=x0+amp*(sin(p.y*w.x+wp.x)+0.5*sin(p.y*w.y+wp.y));
    if(r>=0.5){
        const float cx=x0+amp*(sin(y*w.x+wp.x)+0.5*sin(y*w.y+wp.y));
        vec2 d=vec2(p.x-cx,p.y-y)/r;
        if(d.y<0.0){d.x*=1.0-0.3*d.y;d.y*=0.85;}else d.y*=1.1;   // narrower above, heavier below
        rain_take(best,d,r,rain_cover(length(d),r),0.75);
    }
    // Behind the drop: a clearer wake and a trail of tiny beads, drying.
    if(passed<0.0 || p.y>y-0.5*r)return;
    const float since=s-passed;
    const float wakeFade=present*(1.0-smoothstep(0.0,4.0,since));
    const float band=1.0-smoothstep(1.2*scale,2.4*scale,abs(p.x-wx));
    wake=max(wake,0.35*band*wakeFade);
    const float spacing=5.0*scale,slot=floor(want/spacing);
    const vec4 e=rain_rand(rain_key(vec2(column*64.0+cycle,slot),salt+0x2bu));
    if(e.x>0.65)return;
    const float by=y0+(slot+0.25+0.5*e.y)*spacing;
    const float bx=x0+amp*(sin(by*w.x+wp.x)+0.5*sin(by*w.y+wp.y))+(e.z-0.5)*2.0*scale;
    const float br=(0.7+0.8*e.w)*scale*present*(1.0-smoothstep(0.5,2.5+1.5*e.y,since));
    if(br<0.5)return;
    const vec2 d=(p-vec2(bx,by))/br;
    rain_take(best,d,br,rain_cover(length(d),br),0.5);
}

// Shade a glass pixel whose blended colour is c (0..1): drops and wake.
vec4 glass_rain(vec4 c){
    const float I=clamp(q.rainIntensity,0.0,1.0),t=q.rainTime;
    const float height=2.0/q.invHalf.y,scale=max(1.0,height/1080.0);
    const vec2 p=gl_FragCoord.xy;
    RainHit best=RainHit(vec2(0.0),0.0,0.0,0.0);
    float wake=0.0;
    rain_beads(best,p,9.0*scale,0x11u,0.72*I,0.9*scale,1.5*scale,t);
    rain_beads(best,p,16.0*scale,0x23u,0.58*I,1.4*scale,2.5*scale,t);
    rain_beads(best,p,27.0*scale,0x37u,0.45*I,2.2*scale,3.2*scale,t);
    // Lanes 60/90 px wide: a few sliders at moderate load, many at 1.
    rain_slider(best,wake,p,60.0*scale,scale,0x101u,0.85*I*I,t,height);
    rain_slider(best,wake,p,90.0*scale,scale,0x203u,0.75*I,t,height);
    if(best.cov<=0.0 && wake<=0.0)return c;
    const vec2 at=vec2(q.atlasRect.xy)+(p-vec2(q.glassRect.xy))/float(q.radius);
    const float px=1.0/float(q.radius);                // atlas texels per desktop pixel (blurred mip)
    vec3 under;float clear;
    if(best.cov>0.0){
        // A small inverted lens over the sharper capture.
        const vec2 lens=at-best.d*best.r*1.6*px;
        const vec2 sharp=clamp(2.0*lens,2.0*vec2(q.atlasRect.xy)+0.5,2.0*vec2(q.atlasRect.zw)-0.5)/(2.0*atlasSize);
        const vec2 soft=clamp(lens,vec2(q.atlasRect.xy)+0.5,vec2(q.atlasRect.zw)-0.5)/atlasSize;
        under=mix(textureLod(backdrop,soft,1.0).rgb,textureLod(backdrop,sharp,0.0).rgb,0.8);
        clear=best.clear*best.cov;
    }else{
        const vec2 sharp=clamp(2.0*at,2.0*vec2(q.atlasRect.xy)+0.5,2.0*vec2(q.atlasRect.zw)-0.5)/(2.0*atlasSize);
        under=textureLod(backdrop,sharp,0.0).rgb;
        clear=wake;
    }
    vec3 o=mix(c.rgb,under,clear);
    if(best.cov>0.0){
        const float l=min(length(best.d),1.0),edge=smoothstep(0.45,1.0,l);
        const float top=clamp(-best.d.y,0.0,1.0),bottom=clamp(best.d.y,0.0,1.0);
        o*=1.0-best.cov*edge*(0.18+0.3*top);                     // darker rim, most at the top
        o+=best.cov*(0.16*edge*smoothstep(0.15,0.9,bottom)        // light gathered at the lower edge
                    +0.22*exp(-28.0*dot(best.d-vec2(-0.32,-0.42),best.d-vec2(-0.32,-0.42)))); // highlight
    }
    return vec4(clamp(o,0.0,1.0),c.a);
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
        if(q.rainIntensity>0.0 && glass && (op!=255u || s.a!=255u))color=glass_rain(color);
#endif
    }else if((q.mode&STRAIGHT)!=0u){
        uint a=scale8(s.a,op);
        uvec3 c=(q.mode&OVER_ZERO)!=0u?(s.rgb*a+127u)/255u:s.rgb;
        color=vec4(vec3(c),float(a))/255.0;
    }else color=vec4(scale8(s,op))/255.0;
}
