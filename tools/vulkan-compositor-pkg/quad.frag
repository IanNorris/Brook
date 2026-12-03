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
// drops; and trickles: drops that swell until they break away and run down
// a meandering channel in stick-slip darts, taking the beads in their way
// and leaving a wet film that breaks up into a string of tiny beads, until
// they run off the screen (rain_lane). Each drop is a small clear lens: it
// removes most of the glass tint and shows the sharp capture (atlas mip 0)
// about its centre, with a thin dark rim (heavier below) and a small glint
// at the upper left. Rain changes only the glass part of a pixel: content
// drawn over the tint in the same layer keeps its weight. Positions are
// desktop pixels (one sheet behind every glass surface); the picture is a
// function of the pixel, rainTime and rainIntensity alone, and every timed
// pattern divides 256 s (the renderer wraps rainTime there).
vec4 source_at(uvec2 u);
#ifdef BROOK_RAIN_PROFILE
// Cost profiling builds only (never the shipped shader): a forced intensity
// 0.ABCD draws intensity 0.AB with the parts in the decimal mask CD (0-63)
// switched off: 1 the fade of moving water near content, 2 the films,
// 4 the streaks, 8 the strings and the waiting beads, 16 all moving water,
// 32 the runner's taking of the beads at rest.
int rainOff=0;
#define RAIN_HAS(part) ((rainOff&(part))==0)
#else
#define RAIN_HAS(part) true
#endif
struct RainHit { vec2 d; float l; vec2 c; float r; float clear; float shade; float mover; float when; };
// d: offset in the drop's own frame (highlight, lower rim); l: shaped distance (edge at 1);
// r: radius in pixels, 0 while nothing covers the pixel (the coverage is rain_cover(l,r)).
// mover: 0 a drop at rest; 1 the lane's runner, 2 its streak; +2 the film either leaves
// (3, 4); +4 the upper part of its own tail (5, 6: no glint there). when: the cycle time
// the runner or streak is (was) at this place (rain_mover_content). A bead at rest that
// a runner could take carries minus its full radius in mover and its landing time in
// when until glass_rain has asked the lane (rain_left).

// Mixing hash of a lattice key: four 8-bit uniforms in [0,1).
vec4 rain_rand(uvec3 k){
    uint h=k.x*0x8da6b343u+(k.y*0xd8163841u^k.z*0xcb1ab31fu);
    h^=h>>15;h*=0x2c1b3c6du;h^=h>>12;h*=0x297a2d39u;h^=h>>15;h*=0x6b43a9b5u;h^=h>>16;
    return (vec4(h&255u,(h>>8)&255u,(h>>16)&255u,h>>24)+0.5)/256.0;
}
uvec3 rain_key(vec2 cell,uint salt){return uvec3(uvec2(ivec2(cell)+ivec2(65536)),salt);}
// Coverage of a unit-radius shape of r pixels at shaped distance l (1 px edge).
float rain_cover(float l,float r){return clamp((1.0-l)*r+0.5,0.0,1.0);}
void rain_take(inout RainHit best,vec2 d,float l,vec2 c,float r,float clear,float shade,float mover,float when){
    if(r>best.r && rain_cover(l,r)>0.0)best=RainHit(d,l,c,r,clear,shade,mover,when);     // the larger drop is on top
}
void rain_take(inout RainHit best,vec2 d,float l,vec2 c,float r,float clear,float shade){
    rain_take(best,d,l,c,r,clear,shade,0.0,0.0);
}

// One trickle lane (a column of width lane). Its channel, the meandering
// path water takes down the pane, belongs to the column and never changes,
// so every runner of the lane reuses it. A 32-second cycle per column from
// its own phase: a drop lands and swells for 4-7 s, breaks away and runs
// down the channel in three to six stick-slip steps (a slow creep, then a
// dart that eases out), then gathers speed and runs off the bottom of the
// screen. Half of the steps have a bead waiting just below the place the
// runner sticks: it creeps into the bead, takes it and darts. Behind it the
// channel stays wet: a thin film that breaks up, within a second or two,
// into a string of tiny beads that dry over 3-15 s. In heavy rain a thin
// fast streak follows down the same channel late in the cycle and takes
// what is left of the string. The motion is in closed form both ways (where
// the runner is at a time, when it passed a place), so nothing loops, and
// everything a cycle draws is gone before it ends.
struct Lane { float column,scale,cycle,s,present,x0,amp,y0,R,land,start,P,D,stopT,stopY,vmax,streak,ts,tv,sr; vec2 wp; };
const float RAIN_LANE=80.0;                            // lane width at 1080 lines
const uint RAIN_LANE_SALT=0x101u;
float rain_streak_top(){return -0.12/q.invHalf.y;}     // where a streak starts: 6 % of the height above the screen
struct Step { vec4 k; float n,t0,t1,y0,y1,a; };       // times and travels in step units (never kept: see rain_travel)
const float RAIN_CREEP=0.08;                           // share of a step's travel made while it sticks
const float RAIN_RUNOFF=0.5;                           // seconds to gather speed for the run off the screen
// Knot n of a run (n = 0 .. steps): x and y jitter its time and travel (the
// run starts at knot 0, unjittered), z sets the speed of the slip that
// follows, and w < 0.5 puts a bead below it. The time's jitter leans on the
// travel's, so a long step is not also a short one in time: no step asks
// for more than about 190 px/s over its whole length.
vec4 rain_knot(Lane L,float n){
    vec4 k=rain_rand(rain_key(vec2(L.column,L.cycle*16.0+n),RAIN_LANE_SALT+0xe1u));
    k.x=mix(k.x,k.y,0.6);
    if(n<0.5)k.xy=vec2(0.0);
    return k;
}
// reach: how far from x0 the lane draws anything.
Lane rain_lane(float px,float scale,float density,float fast,float t,float height,out float reach){
    const float lane=RAIN_LANE*scale;const uint salt=RAIN_LANE_SALT;
    Lane L;L.scale=scale;L.column=floor(px/lane);
    const vec4 c=rain_rand(rain_key(vec2(L.column,0.0),salt));
    const float life=t/32.0+c.x;
    L.cycle=mod(floor(life),8.0);                       // 256 s / 32 s
    L.s=fract(life)*32.0;
    const vec4 a=rain_rand(rain_key(vec2(L.column,L.cycle),salt+0x3du));
    vec4 e=vec4(1.0);                                   // no streaks in lighter rain: no need to ask
    if(fast>0.0)e=rain_rand(rain_key(vec2(L.column,L.cycle),salt+0xc3u));
    L.x0=(L.column+0.5+0.3*(c.y-0.5))*lane;L.amp=(2.5+3.5*c.z)*scale;
    L.wp=vec2(c.z,c.w)*6.2831853;
    L.present=smoothstep(a.x,a.x+0.06,density);
    L.land=3.0*a.y;L.start=L.land+4.0+3.0*a.z;         // breaks away at 4-10 s
    const float steps=3.0+floor(4.0*a.w);
    vec4 b=vec4(0.0),k=vec4(0.0);                       // a lane without a trickle needs neither
    if(L.present>0.0)b=rain_rand(rain_key(vec2(L.column,L.cycle),salt+0x95u));
    L.P=0.9+0.4*b.x;L.D=(70.0+50.0*b.y)*scale;         // a step: about a second and 70-120 px
    L.y0=(b.z*1.1-0.1)*height;
    L.R=mix(5.5,9.5,b.w)*scale*L.present;              // 11-19 px wide drops
    if(L.present>0.0)k=rain_knot(L,steps);
    L.stopT=L.start+L.P*(steps+0.6*k.x);L.stopY=L.D*(steps+0.6*k.y);   // <= 18.6 s; off the screen by 22 s
    L.vmax=(330.0+120.0*k.z)*scale;
    L.streak=smoothstep(e.x,e.x+0.06,fast);
    L.ts=22.5+4.5*e.y;L.tv=(460.0+240.0*e.z)*scale;    // off the screen by 29.6 s
    L.sr=(3.2+1.2*e.w)*scale*L.streak;
    // The reach: the channel's swing, and the widest of the swollen runner,
    // a waiting bead beside the channel and the streak. Most of a lane's
    // pixels are outside it and skip the lot.
    reach=L.present>0.0 || L.streak>0.0?1.5*L.amp+max(max(1.16*L.R,0.45*L.R+7.0*scale*L.present),L.sr)+1.5*scale:0.0;
    return L;
}
// The channel: straight falls joined by short sideways jogs at uneven
// intervals (the slow drift also bends the phase of the jogs).
float rain_lane_x(Lane L,float y){
    const vec2 w=vec2(0.043,0.117)/L.scale;
    const float m=sin(y*w.x*0.37+L.wp.y);
    const vec2 s=sin(y*w+L.wp+vec2(1.7,2.9)*m);
    const vec2 k=smoothstep(-0.8,0.8,s)*2.0-1.0;
    return L.x0+L.amp*(0.7*k.x+0.3*k.y+0.5*m);
}
// The step holding v, a time (travel false) or a travel in step units; 0 <= v < the run's end.
Step rain_step(Lane L,float v,bool travel){
    const float n0=floor(v);
    const vec4 k0=rain_knot(L,n0);
    const bool before=v<n0+0.6*(travel?k0.y:k0.x);
    const vec4 k1=rain_knot(L,before?n0-1.0:n0+1.0);
    const vec4 A=before?k1:k0,B=before?k0:k1;
    Step S;S.k=A;S.n=before?n0-1.0:n0;
    S.t0=S.n+0.6*A.x;S.t1=S.n+1.0+0.6*B.x;S.y0=S.n+0.6*A.y;S.y1=S.n+1.0+0.6*B.y;
    // The slip covers the step's travel at 150-240 px/s on average (240-310
    // after taking a bead; the peak is 1.4 times that, under 15 px a frame
    // at 30 Hz); the rest of the step's time is the stick.
    const float rate=(A.w<0.5?240.0+70.0*A.z:150.0+90.0*A.z)*L.scale;
    S.a=clamp(1.0-(S.y1-S.y0)*L.D/(rate*(S.t1-S.t0)*L.P),0.05,0.92);
    return S;
}
// A step's travel (0-1) over its time f (0-1): the creep while it sticks
// (f < a), then the slip: a quick start and a longer ease out, 1-(1-x^1.5)^2.
float rain_ease(float f,float a,out float slope){
    if(f<a){slope=RAIN_CREEP/a;return RAIN_CREEP*f/a;}
    const float x=(f-a)/(1.0-a),u=1.0-x*sqrt(x);
    slope=(1.0-RAIN_CREEP)*3.0*sqrt(x)*u/(1.0-a);
    return RAIN_CREEP+(1.0-RAIN_CREEP)*(1.0-u*u);
}
float rain_ease_inverse(float g,float a){
    if(g<RAIN_CREEP)return a*g/RAIN_CREEP;
    const float y=clamp((g-RAIN_CREEP)/(1.0-RAIN_CREEP),0.0,1.0);
    return a+(1.0-a)*pow(1.0-sqrt(1.0-y),1.0/1.5);
}
// The runner's travel at cycle time s, its speed (px/s) and how much it is
// swollen (it swells for a moment as it takes the bead that waited: 1-1.16).
float rain_travel(Lane L,float s,out float speed,out float swell){
    speed=0.0;swell=1.0;
    if(s<=L.start)return 0.0;
    if(s>=L.stopT){
        const float x=s-L.stopT;
        speed=L.vmax*x*(x+2.0*RAIN_RUNOFF)/((x+RAIN_RUNOFF)*(x+RAIN_RUNOFF));
        return L.stopY+L.vmax*x*x/(x+RAIN_RUNOFF);
    }
    const float v=(s-L.start)/L.P;
    const Step S=rain_step(L,v,false);
    const float f=(v-S.t0)/(S.t1-S.t0);
    float slope;const float e=rain_ease(f,S.a,slope),len=(S.y1-S.y0)*L.D;
    speed=len*slope/((S.t1-S.t0)*L.P);
    if(S.k.w<0.5)swell=1.0+0.16*smoothstep(S.a,S.a+0.06,f)*(1.0-smoothstep(S.a+0.2,1.0,f));
    return S.y0*L.D+len*e;
}
// The cycle time at which the runner passes travel want (it may be still to
// come; -1: never). wait: the bead that waits below the knot of that step
// (rain_runner): its radius before scale (0: none), the cycle time the
// runner takes it, the travel at which the runner sticks above it, and a
// random number for its place beside the channel.
float rain_passed(Lane L,float want,out vec4 wait){
    wait=vec4(0.0);
    if(want<0.0)return -1.0;
    if(want>=L.stopY){
        const float x=(want-L.stopY)/L.vmax;
        return L.stopT+0.5*(x+sqrt(x*x+4.0*x*RAIN_RUNOFF));
    }
    const float v=want/L.D;
    const Step S=rain_step(L,v,true);
    if(S.k.w<0.5)wait=vec4((2.2+4.8*S.k.w)*smoothstep(0.3*S.n,0.3*S.n+2.5,L.s),L.start+L.P*(S.t0+S.a*(S.t1-S.t0)),
                           L.D*(S.y0+RAIN_CREEP*(S.y1-S.y0)),S.k.z);
    return L.start+L.P*(S.t0+(S.t1-S.t0)*rain_ease_inverse((v-S.y0)/(S.y1-S.y0),S.a));
}
// What the lane's runner has left of a bead at c (a scale for its radius
// br; size is its radius at full growth) that landed at rainTime landed:
// nothing once the runner touches it, and a new one gathers there after. A
// drop larger than the runner stays as it is: the water runs through it.
// (Its radius must not change with the pass: beside text that would flip
// the whole-drop content rule and the drop would pop.)
float rain_left(Lane L,vec2 c,float br,float size,float landed){
    if(!RAIN_HAS(32) || L.present<=0.0 || floor(c.x/(RAIN_LANE*L.scale))!=L.column || size>0.9*L.R ||
       abs(c.x-L.x0)>=1.5*L.amp+L.R+br)return 1.0;     // beyond the channel's swing: never touched
    if(abs(c.x-rain_lane_x(L,c.y))>=L.R+br)return 1.0;
    vec4 wait;const float passed=rain_passed(L,c.y-L.y0-0.6*(L.R+br),wait);
    if(passed<0.0 || passed>L.s || q.rainTime-L.s+passed<landed)return 1.0;
    return smoothstep(passed+2.0,passed+9.0,L.s);       // whole again by 31 s
}

// Static drops: at most one per cell, centred anywhere in it, with radius
// at most half a cell, so the 2x2 cells nearest the pixel hold every drop
// that can cover it. 64-second lives from each cell's phase: a drop lands,
// rests, and evaporates over the last part of its life.
void rain_bead(inout RainHit best,vec2 p,vec2 g,float cell,uint salt,float density,float rMin,float rMax,float tail,
               float clear,float shade,float t){
    const float phase=rain_rand(rain_key(g,salt)).x;
    const float life=t/64.0+phase;
    const float cycle=mod(floor(life),4.0);             // 256 s / 64 s
    const vec4 a=rain_rand(rain_key(g,salt+0x51u+uint(cycle)*0x1000u));
    const float present=smoothstep(a.x,a.x+0.06,density);
    if(present<=0.0)return;
    const vec4 b=rain_rand(rain_key(g,salt+0xa7u+uint(cycle)*0x1000u));
    const float age=fract(life);
    const float size=mix(rMin,rMax,pow(b.x,tail))*present;
    const float r=size*smoothstep(0.0,0.006,age)*(1.0-smoothstep(0.55+0.3*b.y,1.0,age));
    if(r<0.45)return;
    const vec2 c=(g+a.zw)*cell;
    if(dot(p-c,p-c)>3.0*r*r || r<=best.r)return;
    vec2 d=(p-c)/r;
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
    rain_take(best,d,length(d),c,r,clear,shade,shade>0.0?-size:0.0,t-age*64.0);   // the lane is asked later (glass_rain)
}
void rain_beads(inout RainHit best,vec2 p,float cell,uint salt,float density,float rMin,float rMax,float tail,
                float clear,float shade,float t){
    if(density<=0.0)return;
    const vec2 f=p/cell,g=floor(f),side=vec2(fract(f.x)<0.5?-1.0:1.0,fract(f.y)<0.5?-1.0:1.0);
    for(int i=0;i<4;++i)
        rain_bead(best,p,g+side*vec2(float(i&1),float(i>>1)),cell,salt,density,rMin,rMax,tail,clear,shade,t);
}

// A running drop of radius r at c: bead-shaped at rest, drawn out into a
// teardrop with a tail of up to three radii as it gathers speed (stretch 0-1).
// The drop and the film behind it are one body of water on one path: above
// its centre the drop is drawn about cx, the channel's x at the pixel's own
// row, so the tail bends with the channel exactly as the film does; and
// where a film of half-width film (px) follows at that row, the tail is no
// narrower than the film, has no end of its own, and takes the film's
// shading (filmShade) towards its top, so the one runs into the other.
void rain_head(inout RainHit best,vec2 p,vec2 c,float cx,float film,float filmShade,float r,float stretch,float mover,float when){
    if(r<0.5)return;
    vec2 d=(p-c)/r;
    float l,clear=0.9,shade=1.0;
    if(d.y<0.0){
        const float tl=1.25+1.75*stretch,u=-d.y/tl;
        if(u>=1.0)return;
        const float f=film/r,joined=smoothstep(0.0,0.15,f),t=joined*smoothstep(0.5,1.0,u);
        const float hw=max(max(mix(sqrt(1.0-u*u),(1.0-u)*(1.0+0.8*u),stretch),f),1e-3);
        d=vec2((p.x-cx)/(r*hw),mix(-2.0*u,0.3,t));l=max(u*(1.0-joined),abs(d.x));
        clear=mix(0.9,0.55,t);shade=mix(1.0,filmShade,t);
        if(u>0.5)mover+=4.0;
    }else{
        d.y/=1.3-0.25*stretch;l=length(d);
    }
    rain_take(best,d,l,c,r,clear,shade,mover,when);
}
// All a lane draws at pixel p. One thing runs in a lane at a time: the
// runner, off the screen by 22 s of the cycle, then (in heavy rain) the
// streak, a small fast drop on a thin tail that fades in about a second.
// So there is one running drop, one film and one small bead to draw here.
void rain_runner(inout RainHit best,vec2 p,Lane L,float scale){
    const float wx=rain_lane_x(L,p.y),dx=p.x-wx,top=rain_streak_top();
    const bool streak=RAIN_HAS(4) && L.streak>0.0 && L.s>L.ts;
    const float ys=streak?top+L.tv*(L.s-L.ts):-1e6;
    // Nothing of the trickle is above the place it began (its tail is at
    // most 3.5 R long); the streak and its tail are gone within 3.6 s.
    const bool trickle=L.present>0.0 && L.s>=L.land && p.y>=L.y0-4.0*L.R;
    if(!trickle && !(streak && L.s<L.ts+3.8))return;
    // The running drop: the streak, or the runner, which lands as a bead,
    // swells until it breaks away, and swells again for a moment with each
    // bead it takes.
    float y=ys,r=L.sr,stretch=1.0;
    if(!streak){
        float speed,swell;
        y=L.y0+rain_travel(L,L.s,speed,swell);
        r=L.R*smoothstep(L.land,L.land+0.2,L.s)*mix(0.5,1.0,smoothstep(L.land,L.start,L.s))*swell;
        stretch=smoothstep(20.0*scale,260.0*scale,speed);
    }
    // Nothing is further than the lane's widest part from the channel at this row and from the drop.
    const float hx=rain_lane_x(L,y),wide=max(max(1.16*L.R,0.45*L.R+7.0*scale*L.present),L.sr)+1.5*scale;
    if(p.x<min(wx,hx)-wide || p.x>max(wx,hx)+wide)return;
    // What the runner left at this row: the wet film, rounded off where the
    // run began and breaking up at a time that varies along the channel.
    const float want=p.y-L.y0;
    float passed=-1.0,dried=1.0,hw=0.0,filmShade=1.0,filmMover=3.0;
    vec4 wait=vec4(0.0);
    bool behind=false;
    if(trickle){
        passed=rain_passed(L,want,wait);
        behind=passed>=0.0 && passed<=L.s && (streak || p.y<=y);
        const float breakup=0.6+0.7*(1.0+sin(want*0.19/scale+L.wp.y)),wet=0.42*L.R+0.5*scale*L.present;
        dried=smoothstep(breakup,breakup+0.6,L.s-passed);
        if(behind)hw=wet*sqrt(min(want/max(wet,1e-3),1.0))*(1.0-dried);
    }
    float filmWhen=passed;
    if(streak && p.y<ys){                               // the streak has been here since: its tail, lit like a bead of the string
        hw=(0.6*L.sr+0.4*scale*L.streak)*(1.0-smoothstep(0.05,1.1,(ys-p.y)/L.tv));
        filmShade=1.5;filmMover=4.0;filmWhen=L.ts+(p.y-top)/L.tv;
    }
    // Once it has left its place the runner leans into the channel (see rain_head).
    rain_head(best,p,vec2(hx,y),streak?wx:mix(hx,wx,smoothstep(0.0,0.5*L.R,y-L.y0)),hw,filmShade,r,stretch,streak?2.0:1.0,L.s);
    if(RAIN_HAS(2) && hw>0.3*scale)rain_take(best,vec2(dx/hw,0.3),abs(dx)/hw,vec2(wx,p.y),hw,0.55,filmShade,filmMover,filmWhen);
    if(!trickle || !RAIN_HAS(8))return;
    // One small bead: ahead of the runner the bead that waits below the knot
    // of this pixel's step until the runner darts (they touch as the stick
    // ends); behind it a bead of the string the film leaves, three quarters
    // of its size until the film dries (so it comes out of the film rather
    // than sitting in it), the larger lasting longer, and gone when a streak
    // has passed.
    float by=0.0,bx=0.0,br=0.0,sag=1.0,cap=1.0,clear=0.8,shade=1.6;   // shade > 1: a bead of the string
    if(!behind){
        if(wait.x>0.0 && L.s<wait.y){
            br=wait.x*scale*L.present;by=L.y0+wait.z+1.3*L.R+1.2*br-2.0*scale;bx=(wait.w-0.5)*0.9*L.R;
            sag=1.35;cap=1.2;clear=0.85;shade=1.0;
        }
    }else{
        const float spacing=11.0*scale,slot=floor(want/spacing),since=L.s-passed;
        const vec4 e=rain_rand(rain_key(vec2(L.column*64.0+L.cycle,slot),RAIN_LANE_SALT+0x2bu));
        by=L.y0+(slot+0.36+0.28*e.z)*spacing;bx=(e.w-0.5)*2.4*scale;
        const float life=3.0+9.0*e.y+3.0*e.w;
        if(e.x<=0.62 && by>=ys)
            br=(1.2+2.2*e.y*sqrt(e.y))*scale*L.present*smoothstep(0.0,0.5,since)*(0.75+0.25*dried)*
               (1.0-smoothstep(0.6*life,life,since))*(1.0-smoothstep(27.0,30.5,L.s));
    }
    if(br<0.5)return;
    const vec2 bc=vec2(rain_lane_x(L,by)+bx,by);
    vec2 d=(p-bc)/br;
    d.y/=d.y>0.0?sag:cap;
    rain_take(best,d,length(d),bc,br,clear,shade);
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
// Content is any layer alpha above the glass tint (text, icons, hairlines, any other UI): nothing here knows what it is.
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
// A coarser form for the places a runner is about to reach or has just left:
// the centre and eight points on the outer ring. (Six were too few: rows of
// text slipped between them and the fade flickered.)
float rain_near_content(vec2 c,float r,float ta,float scale){
    const ivec2 hi=ivec2(q.dstSize)-1;
    const vec2 ring[8]=vec2[8](vec2(1.0,0.0),vec2(0.707,0.707),vec2(0.0,1.0),vec2(-0.707,0.707),vec2(-1.0,0.0),vec2(-0.707,-0.707),vec2(0.0,-1.0),vec2(0.707,-0.707));
    float m=rain_content(source_at(uvec2(clamp(ivec2(c)-q.dst,ivec2(0),hi))).a,ta);
    for(int i=0;i<8;++i)
        m=max(m,rain_content(source_at(uvec2(clamp(ivec2(c+(r+3.0*scale)*ring[i])-q.dst,ivec2(0),hi))).a,ta));
    return m;
}
// The same rule for water that moves (the lane's runner, or its streak), as
// a share hidden, 0-1. A runner that hid only while it touched content would
// blink in the gaps between rows of text, so it is hidden by what it touches
// over 0.1 s either side of the time `when`: wholly while it touches, two
// thirds 50 ms before or after, a third at 100 ms. It is gone before it
// reaches the content, comes back over about 150 ms once it is clear, and
// stays hidden through a gap it crosses faster than that. The disk is the
// runner's largest (it swells as it takes a bead), so the test does not
// change with its size. The caller has tested the drop itself in full where
// it is now (film < 0); a film (its half-width) is hidden as its runner was
// when it laid that part, and by what is beside the film itself.
float rain_mover_content(Lane L,bool streak,float film,float when,float ta,float scale){
    float m=0.0;
    for(int i=-2;i<=2;++i){
        if(i==0 && film<0.0)continue;
        const float s=when+0.05*float(i);
        float speed,swell;
        const float y=streak?rain_streak_top()+L.tv*(s-L.ts):L.y0+rain_travel(L,s,speed,swell);
        const float hit=rain_near_content(vec2(rain_lane_x(L,y),y),i==0?film:streak?L.sr:1.16*L.R,ta,scale);
        m=max(m,(1.0-abs(float(i))/3.0)*smoothstep(0.05,0.4,hit));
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
#ifdef BROOK_RAIN_PROFILE
    const float I=floor(clamp(q.rainIntensity,0.0,1.0)*100.0+0.001)/100.0,t=q.rainTime;
    rainOff=int(fract(clamp(q.rainIntensity,0.0,1.0)*100.0+0.001)*100.0+0.5);
#else
    const float I=clamp(q.rainIntensity,0.0,1.0),t=q.rainTime;
#endif
    const float height=2.0/q.invHalf.y,scale=max(1.0,height/1080.0);
    const vec2 p=gl_FragCoord.xy;
    // Density keeps rising to 1: a light shower at 0.3, pouring at 1.
    // A trickle in one lane in ten in the lightest rain (rare, but there to
    // be seen), in half at 0.7 and in all when it pours; the thin fast
    // streaks only in heavy rain.
    const float trickles=smoothstep(0.05,0.2,I)*(0.1+0.9*pow(clamp((I-0.2)/0.8,0.0,1.0),1.6));
    float reach;
    const Lane L=rain_lane(p.x,scale,trickles,0.7*clamp((I-0.5)/0.5,0.0,1.0),t,height,reach);
    RainHit best=RainHit(vec2(0.0),0.0,vec2(0.0),0.0,0.0,0.0,0.0,0.0);
    if(I>0.0)rain_bead(best,p,floor(p/(12.0*scale)),12.0*scale,0x11u,0.6*I,0.5*scale,1.0*scale,1.0,0.22,0.0,t); // mist, 1-2 px: own cell only
    rain_beads(best,p,22.0*scale,0x23u,0.95*pow(I,1.8),2.0*scale,6.0*scale,2.4,0.85,1.0,t); // 4-12 px
    rain_beads(best,p,64.0*scale,0x37u,0.6*pow(I,2.5),7.0*scale,12.0*scale,1.6,0.9,1.0,t);       // 14-24 px
    // The beads at rest are found without the lane; its runner takes the
    // one on top, if it has touched it (asked once here, not for every bead).
    if(best.mover<0.0){
        const float left=rain_left(L,best.c,best.r,-best.mover,best.when);
        if(left<1.0){
            best.r*=left;best.d/=max(left,1e-3);best.l/=max(left,1e-3);
            if(best.r<0.45 || rain_cover(best.l,best.r)<=0.0)best.r=0.0;
        }
        best.mover=0.0;
    }
    if(RAIN_HAS(16) && abs(p.x-L.x0)<reach)rain_runner(best,p,L,scale);
    if(best.r<=0.0)return c;
    const float cov=rain_cover(best.l,best.r);
    const vec4 tint=rain_tint(ivec2(p),own);
    const float ac=rain_content(own.a,tint.a);
    if(ac>=1.0)return c;
    // The water sits behind the content: drops touching text or icons fade
    // out whole (a running drop by its largest disk, so its swelling changes
    // nothing), and moving water also fades as it nears them.
    const bool mover=best.mover>0.5,film=best.mover>2.5 && best.mover<4.5,streak=mod(best.mover,2.0)<0.5;
    float hidden=film?0.0:smoothstep(0.05,0.4,rain_drop_content(best.c,mover?streak?L.sr:1.16*L.R:best.r,tint.a,scale));
    if(RAIN_HAS(1) && mover && hidden<1.0)
        hidden=max(hidden,rain_mover_content(L,streak,film?best.r:-1.0,best.when,tint.a,scale));
    const float keep=(1.0-ac)*(1.0-0.85*hidden);
    if(keep<=0.0)return c;
    const vec2 at=vec2(q.atlasRect.xy)+(p-vec2(q.glassRect.xy))/float(q.radius);
    const vec3 B=textureLod(backdrop,clamp(at,vec2(q.atlasRect.xy)+0.5,vec2(q.atlasRect.zw)-0.5)/atlasSize,1.0).rgb;
    const vec3 G=ac>0.0?tint.rgb*tint.a+B*(1.0-tint.a):c.rgb;
    vec3 g=G;
    {
        // Clear water: what is directly behind, upright, magnified about 1.1x,
        // sharp (mip 0), a touch cooler and lifted; never darker than the frost.
        const vec2 src=best.c+(p-best.c)/1.1;
        // Partly clear: the frost still shows through, so a drop is a soft
        // lens on the glass rather than a hole in it.
        g=mix(g,rain_water(rain_sharp(vec2(q.atlasRect.xy)+(src-vec2(q.glassRect.xy))/float(q.radius)),G),0.8*best.clear*cov);
        const float edge=smoothstep(0.8,1.0,best.l)*cov*smoothstep(1.5,5.0,best.r);
        g*=1.0-best.shade*edge*(0.10+0.26*clamp(best.d.y,0.0,1.0));         // dark rim, heavier below
        // Specular glint: a small, sharp reflection of the light at the upper
        // left, and a faint caustic crescent just inside the lower right rim.
        const float big=smoothstep(2.5,6.0,best.r);
        const vec2 h=best.d-vec2(-0.32,-0.42);
        g+=vec3(1.0,0.99,0.96)*best.shade*cov*big*(best.mover>4.5?0.0:0.8)*exp(-90.0*dot(h,h));
        const float crescent=smoothstep(0.55,0.8,best.l)*(1.0-smoothstep(0.82,0.95,best.l))*
                             clamp(dot(normalize(best.d+1e-4),vec2(0.55,0.83)),0.0,1.0);
        g+=(0.10+0.6*G)*best.shade*cov*smoothstep(1.5,4.0,best.r)*0.7*crescent;
        // The string's beads and the streak's tail (shade > 1) are too small
        // for a rim: darker at the upper left and lit at the lower right instead.
        const float bead=max(best.shade-1.0,0.0)*cov,tone=dot(best.d,vec2(0.55,0.83));
        g*=1.0-0.2*bead*clamp(0.4-tone,0.0,1.0);
        g+=(0.10+0.6*G)*0.6*bead*clamp(tone,0.0,1.0);
    }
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
