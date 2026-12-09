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
// The pointer's nudges (glass_rain.h struct GlassRainNudgeBlock, oldest first; rain_nudged).
struct RainNudge { vec4 seg; vec4 info; vec4 drop; vec4 from; };   // info: rain time, reach, push, wobble
layout(std140,set=3,binding=0) uniform RainNudges { uvec4 count; RainNudge e[16]; } nudges;
#endif
layout(push_constant) uniform Quad {
    ivec4 rect; vec2 invHalf; ivec2 dst; uvec2 dstSize; uvec2 src; uvec2 srcSize; vec2 scale; uint opacity; uint mode;
    uint rainTuneA; uint rainTuneB;                     // struct QuadGlassPush: the rain's tuning bytes (rain_tune)
    ivec4 glassRect; ivec4 atlasRect; uint radius; float rainTime; float rainIntensity; uint rainTuneC;
} q;
layout(location=0) out vec4 color;
const uint STRAIGHT=1u,OPAQUE=2u,OVER_ZERO=4u,FETCH_SAMPLER=8u,FETCH_DIVIDE=16u,READ_DESTINATION=32u,RAIN_MIST_ONLY=64u,CLIENT_BODY=128u,ATLAS_RAIN_VIEW=1024u;
uint scale8(uint x,uint f){return (x*f+127u)/255u;}
uvec4 scale8(uvec4 x,uint f){return (x*f+127u)/255u;}
#ifdef BROOK_QUAD_BLUR
const vec2 atlasSize=vec2(1024.0,1024.0); // QUAD_BACKDROP_WIDTH/HEIGHT >> QUAD_BACKDROP_FINAL
// The tile's blurred backdrop (quad_backdrop.h): glassRect.xy is the origin
// of its capture rectangle (.zw pack the glass rectangle itself, rain_glass),
// atlasRect the capture's texels in the sampled mip and radius the desktop
// pixels per texel. One bilinear tap, clamped to the tile.
// Without rain the bound view holds that mip alone (lod 0); with rain it
// holds mips 0..QUAD_BACKDROP_FINAL and the blurred mip is lod 1.
vec4 glass_backdrop() {
    const vec2 at=vec2(q.atlasRect.xy)+(gl_FragCoord.xy-vec2(q.glassRect.xy))/float(q.radius);
    return textureLod(backdrop,clamp(at,vec2(q.atlasRect.xy)+0.5,vec2(q.atlasRect.zw)-0.5)/atlasSize,(q.mode&ATLAS_RAIN_VIEW)!=0u?1.0:0.0);
}

// ---- Rain on glass (rainIntensity > 0 only; quad_pass.c glass_rain.h) ----
// Water on the outside of a frosted pane seen from a dim room, and all of
// it on its way down. A faint mist of micro-beads comes and goes. Beads
// (long-tailed sizes, slightly irregular, flattened and bottom-heavy) and a
// few large drops land, rest for a while, then let go and slide off the
// glass on a thin tail (rain_beads). Trickles (rain_lane): a drop swells,
// breaks away and runs down a gently curving channel in a few quick
// stick-slip darts, taking the beads in its way and leaving a wet film; in
// some lanes a small fast follower then runs down the same wet path.
// Nothing but the mist dries where it sits.
// Each drop is a small clear lens: it removes most of the glass tint and
// shows the sharp capture (atlas mip 0) about its centre, with a thin dark
// rim (heavier below) and a small glint at the upper left. Rain changes
// only the glass part of a pixel: content drawn over the tint in the same
// layer keeps its weight. Bead positions are desktop pixels (one sheet
// behind every glass surface); moving water begins only on the glass it is
// drawn on (the glass rectangle, clear of content: rain_start_content). The
// picture is a function of the pixel, rainTime, rainIntensity and the
// tuning bytes alone, and every timed pattern divides 256 s (the renderer
// wraps rainTime there).
vec4 source_at(uvec2 u);
// Live tuning (glass_rain.h GLASS_RAIN_TUNE_*, /tmp/brook-glass-rain-params):
// thirteen bytes, each a multiplier in 64ths, so 64 is 1 and the built-in
// look. Twelve are in the three tuning words; the last is in bits 16-23 of
// mode. Five of them at 0 switch a part of the rain off altogether, and its
// work with it (so its cost can be found on the real GPU): runners (all the
// lanes' water), slide_speed (the beads' sliding off), film (films and thin
// tails), beads, mist; fade at 0 skips the fade of moving water near content.
const int RAIN_TUNE_RUNNER_SPEED=0,RAIN_TUNE_SLIDE_SPEED=1,RAIN_TUNE_SWELL=2,RAIN_TUNE_MEANDER=3,RAIN_TUNE_MEANDER_FREQ=4,
          RAIN_TUNE_RUNNERS=5,RAIN_TUNE_STREAKS=6,RAIN_TUNE_BEADS=7,RAIN_TUNE_MIST=8,RAIN_TUNE_SIZE=9,RAIN_TUNE_FILM=10,
          RAIN_TUNE_GLINT=11,RAIN_TUNE_FADE=12;
float rain_tune(int i){
    const uint w=i<4?q.rainTuneA:i<8?q.rainTuneB:i<12?q.rainTuneC:q.mode>>16;
    return float((w>>uint(8*(i&3)))&255u)/64.0;
}
// The glass rectangle this draw belongs to (x0, y0, x1, y1), as desktop pixels.
vec4 rain_glass(){
    return vec4(q.glassRect.z&0xffff,q.glassRect.w&0xffff,(q.glassRect.z>>16)&0xffff,(q.glassRect.w>>16)&0xffff);
}
struct RainHit { vec2 d; float l; vec2 c; float r; float clear; float shade; float mover; float when; };
// d: offset in the drop's own frame (highlight, lower rim); l: shaped distance (edge at 1);
// r: radius in pixels, 0 while nothing covers the pixel (the coverage is rain_cover(l,r)).
// mover: 0 a drop at rest; 1 the lane's runner, 2 its follower; +2 the film either leaves
// (3, 4); +4 the upper part of its own tail (5, 6); 9 a bead sliding off (13 the upper
// part of its tail), 10 the thin tail behind it. when: for the lane's water the cycle time
// it is (was) at this place, for a sliding bead the row it rested at (rain_mover_content).
// A bead at rest that a runner could take carries minus its full radius in mover and its
// landing time in when until glass_rain has asked the lane (rain_left).

// Mixing hash of a lattice key, and four 8-bit uniforms in [0,1) from it;
// rain_more turns one hash into a second, for four numbers more at little cost.
uint rain_hash(uvec3 k){
    uint h=k.x*0x8da6b343u+(k.y*0xd8163841u^k.z*0xcb1ab31fu);
    h^=h>>15;h*=0x2c1b3c6du;h^=h>>12;h*=0x297a2d39u;h^=h>>15;h*=0x6b43a9b5u;h^=h>>16;
    return h;
}
vec4 rain_bytes(uint h){return (vec4(h&255u,(h>>8)&255u,(h>>16)&255u,h>>24)+0.5)/256.0;}
vec4 rain_rand(uvec3 k){return rain_bytes(rain_hash(k));}
uint rain_more(uint h){h^=h>>13;h*=0x9e3779b1u;h^=h>>16;return h;}
uvec3 rain_key(vec2 cell,uint salt){return uvec3(uvec2(ivec2(cell)+ivec2(65536)),salt);}
// Coverage of a unit-radius shape of r pixels at shaped distance l (1 px edge).
float rain_cover(float l,float r){return clamp((1.0-l)*r+0.5,0.0,1.0);}
void rain_take(inout RainHit best,vec2 d,float l,vec2 c,float r,float clear,float shade,float mover,float when){
    if(r>best.r && rain_cover(l,r)>0.0)best=RainHit(d,l,c,r,clear,shade,mover,when);     // the larger drop is on top
}
void rain_take(inout RainHit best,vec2 d,float l,vec2 c,float r,float clear,float shade){
    rain_take(best,d,l,c,r,clear,shade,0.0,0.0);
}
float rain_content(float a,float ta);
// The most content over the disk (centre c, radius r) where moving water is
// to begin, as rain_drop_content finds it for a drop at rest there (the
// same seventeen places), so the two agree: a runner lands only on clear
// glass, and a bead slides off as visible as it was at rest. Nothing comes
// out from under text. The pixel asking is elsewhere, so the tint's alpha
// is taken as the least seen (its own or a tap's); a tap off the layer's
// glass (alpha 0) is not content and does not count.
float rain_start_content(vec2 c,float r,float ownA,float scale){
    const ivec2 hi=ivec2(q.dstSize)-1;
    float lo=ownA>0.0?ownA:1.0,top=0.0;
    for(int i=-1;i<16;++i){
        const float rr=i<0?0.0:i<8?0.55*r:r+3.0*scale,a=0.785398*(float(i&7)+(i<8?0.0:0.5));
        const float x=source_at(uvec2(clamp(ivec2(c+rr*vec2(cos(a),sin(a)))-q.dst,ivec2(0),hi))).a;
        if(x>0.0){lo=min(lo,x);top=max(top,x);}
    }
    return rain_content(top,lo);
}
const float RAIN_CLEAR=0.05;                           // content up to this share does not hide a drop (glass_rain)

// One trickle lane (a column of RAIN_LANE pixels at 1080 lines). Its
// channel, a gently curving path down the pane, belongs to the column and
// never changes. An 8-second cycle per column from its own phase: a drop
// lands on the glass rectangle (only where there is room: rain_lane; and
// only clear of content: rain_water), swells for half a second or a second,
// breaks away and runs down the channel in one to three quick stick-slip
// steps (a short creep, then a dart that eases out), then gathers speed and
// runs off the bottom: it is off a panel within a couple of seconds. Behind
// it the channel stays wet: a thin film that breaks up within half a
// second. In some lanes (more in heavy rain) a small fast follower then
// starts where the runner did, once the runner has left the glass, and runs
// down the same wet path on a thin tail. The motion is in closed form both
// ways (where the runner is at a time, when it passed a place), so nothing
// loops, and everything a cycle draws is gone before it ends.
struct Lane { float column,scale,cycle,s,present,x0,amp,y0,R,land,start,P,D,stopT,stopY,vmax,ts,tv,sr; vec2 wp; };
const float RAIN_LANE=80.0;                            // lane width at 1080 lines
const uint RAIN_LANE_SALT=0x101u;
struct Step { float n,t0,t1,y0,y1,a; };               // times and travels in step units (never kept: see rain_travel)
const float RAIN_CREEP=0.08;                           // share of a step's travel made while it sticks
const float RAIN_RUNOFF=0.25;                          // seconds to gather speed for the run off the glass
const float RAIN_FOLLOW=0.15;                          // the same for the follower
// Knot n of a run (n = 0 .. steps): x and y jitter its time and travel (the
// run starts at knot 0, unjittered) and z sets the speed of the slip that
// follows. The time's jitter leans on the travel's, so a long step is not
// also a short one in time.
vec4 rain_knot(Lane L,float n){
    vec4 k=rain_rand(rain_key(vec2(L.column,L.cycle*16.0+n),RAIN_LANE_SALT+0xe1u));
    k.x=mix(k.x,k.y,0.6);
    if(n<0.5)k.xy=vec2(0.0);
    return k;
}
// The channel: two slow curves, a few pixels to either side.
float rain_lane_x(Lane L,float y){
    const vec2 s=sin(y*vec2(0.019,0.047)*rain_tune(RAIN_TUNE_MEANDER_FREQ)/L.scale+L.wp);
    return L.x0+L.amp*(s.x+0.5*s.y);
}
// reach: how far from x0 the lane draws anything.
Lane rain_lane(float px,float scale,float density,float fast,float t,out float reach){
    const float lane=RAIN_LANE*scale;const uint salt=RAIN_LANE_SALT;
    Lane L;L.scale=scale;L.column=floor(px/lane);
    const vec4 c=rain_rand(rain_key(vec2(L.column,0.0),salt));
    const float life=t/8.0+c.x;
    L.cycle=mod(floor(life),32.0);                      // 256 s / 8 s
    L.s=fract(life)*8.0;
    const vec4 a=rain_rand(rain_key(vec2(L.column,L.cycle),salt+0x3du));
    L.x0=(L.column+0.5+0.3*(c.y-0.5))*lane;L.amp=(0.8+1.2*c.z)*scale*rain_tune(RAIN_TUNE_MEANDER);
    L.wp=vec2(c.z,c.w)*6.2831853;
    L.present=smoothstep(a.x,a.x+0.06,density);
    vec4 b=vec4(0.0),e=vec4(1.0),k=vec4(0.0);           // a lane without a trickle needs none of them
    if(L.present>0.0){
        b=rain_rand(rain_key(vec2(L.column,L.cycle),salt+0x95u));
        e=rain_rand(rain_key(vec2(L.column,L.cycle),salt+0xc3u));
    }
    L.land=2.0*a.y;L.start=min(L.land+(0.5+0.5*a.z)*rain_tune(RAIN_TUNE_SWELL),3.0);   // breaks away by 3 s
    const float steps=1.0+floor(2.999*a.w);
    L.P=0.22+0.12*b.x;L.D=(90.0+60.0*b.y)*scale;       // a step: about a third of a second and 90-150 px
    // It begins on this glass, in its upper three quarters, and only where
    // the glass is tall enough for a run and the whole drop is on it:
    // otherwise the lane has no trickle this cycle.
    const vec4 g=rain_glass();
    L.y0=g.y+(g.w-g.y)*(0.03+0.72*b.z);
    L.R=mix(5.5,9.5,b.w)*scale*rain_tune(RAIN_TUNE_SIZE)*L.present;   // 11-19 px wide drops
    const float x=rain_lane_x(L,L.y0);
    if(g.w-g.y<150.0*scale || x<g.x+L.R || x>g.z-L.R){L.present=0.0;L.R=0.0;}
    if(L.present>0.0)k=rain_knot(L,steps);
    L.stopT=L.start+L.P*(steps+0.6*k.x);L.stopY=L.D*(steps+0.6*k.y);   // <= 4.3 s and 540 px
    L.vmax=(800.0+300.0*k.z)*scale*rain_tune(RAIN_TUNE_RUNNER_SPEED);
    // The follower starts a moment after the runner has left the bottom of
    // the glass, so one thing runs in a lane at a time (99: none).
    const float streak=L.present>0.0?smoothstep(e.x,e.x+0.06,fast):0.0,w=max(g.w+4.0*L.R-L.y0-L.stopY,0.0)/L.vmax;
    L.ts=streak>0.0?L.stopT+0.5*(w+sqrt(w*w+4.0*w*RAIN_RUNOFF))+0.3+0.5*e.y:99.0;
    L.tv=(1000.0+400.0*e.z)*scale*rain_tune(RAIN_TUNE_RUNNER_SPEED);
    L.sr=(3.2+1.2*e.w)*scale*rain_tune(RAIN_TUNE_SIZE)*streak;
    // The reach: the channel's swing and the runner. Most of a lane's
    // pixels are outside it and skip the lot.
    reach=L.present>0.0?1.5*L.amp+L.R+1.5*scale:0.0;
    return L;
}
// The step holding v, a time (travel false) or a travel in step units; 0 <= v < the run's end.
Step rain_step(Lane L,float v,bool travel){
    const float n0=floor(v);
    const vec4 k0=rain_knot(L,n0);
    const bool before=v<n0+0.6*(travel?k0.y:k0.x);
    const vec4 k1=rain_knot(L,before?n0-1.0:n0+1.0);
    const vec4 A=before?k1:k0,B=before?k0:k1;
    Step S;S.n=before?n0-1.0:n0;
    S.t0=S.n+0.6*A.x;S.t1=S.n+1.0+0.6*B.x;S.y0=S.n+0.6*A.y;S.y1=S.n+1.0+0.6*B.y;
    // The slip covers the step's travel at 520-780 px/s on average (the peak
    // is 1.4 times that); the rest of the step's time is the stick, never
    // long enough for the film to dry.
    const float rate=(520.0+260.0*A.z)*L.scale*rain_tune(RAIN_TUNE_RUNNER_SPEED);
    S.a=clamp(1.0-(S.y1-S.y0)*L.D/(rate*(S.t1-S.t0)*L.P),0.05,0.85);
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
// The runner's travel at cycle time s and its speed (px/s).
float rain_travel(Lane L,float s,out float speed){
    speed=0.0;
    if(s<=L.start)return 0.0;
    if(s>=L.stopT){
        const float x=s-L.stopT;
        speed=L.vmax*x*(x+2.0*RAIN_RUNOFF)/((x+RAIN_RUNOFF)*(x+RAIN_RUNOFF));
        return L.stopY+L.vmax*x*x/(x+RAIN_RUNOFF);
    }
    const float v=(s-L.start)/L.P;
    const Step S=rain_step(L,v,false);
    float slope;const float e=rain_ease((v-S.t0)/(S.t1-S.t0),S.a,slope),len=(S.y1-S.y0)*L.D;
    speed=len*slope/((S.t1-S.t0)*L.P);
    return S.y0*L.D+len*e;
}
// The cycle time at which the runner passes travel want (it may be still to come; -1: never).
float rain_passed(Lane L,float want){
    if(want<0.0)return -1.0;
    if(want>=L.stopY){
        const float x=(want-L.stopY)/L.vmax;
        return L.stopT+0.5*(x+sqrt(x*x+4.0*x*RAIN_RUNOFF));
    }
    const float v=want/L.D;
    const Step S=rain_step(L,v,true);
    return L.start+L.P*(S.t0+(S.t1-S.t0)*rain_ease_inverse((v-S.y0)/(S.y1-S.y0),S.a));
}
// The follower's fall from the place the runner began, tau seconds after it starts.
float rain_follow(Lane L,float tau){return tau<=0.0?0.0:L.tv*tau*tau/(tau+RAIN_FOLLOW);}
// What the lane's runner had left, at cycle time s, of a bead at c (a scale
// for its radius br) that landed at rainTime landed: nothing once the
// runner touches it (it has gone into the runner); a new one lands there
// later in the cycle, each at its own moment, as if it had just fallen.
// Every bead is back by RAIN_BACK, more than a slide's two seconds before
// the cycle ends, so a bead sliding as the cycle turns was there to let go.
const float RAIN_BACK=5.92;
float rain_left(Lane L,float s,vec2 c,float br,float landed,float ownA){
    if(L.present<=0.0 || s>=RAIN_BACK || floor(c.x/(RAIN_LANE*L.scale))!=L.column ||
       abs(c.x-L.x0)>=1.5*L.amp+L.R+br)return 1.0;     // beyond the channel's swing: never touched
    if(abs(c.x-rain_lane_x(L,c.y))>=L.R+br)return 1.0;
    // The drop that lands takes what is under it as it grows (or a bead
    // would be left sitting where the runner began once it had gone).
    const vec2 from=vec2(rain_lane_x(L,L.y0),L.y0);
    const bool under=length(c-from)<L.R+0.6*br;
    const float passed=under?L.land:rain_passed(L,c.y-L.y0-0.6*(L.R+br));
    // A runner as late as this leaves the bead (it runs over it).
    if(passed<0.0 || passed>s || passed>RAIN_BACK-0.5 || q.rainTime-L.s+passed<landed)return 1.0;
    const float back=min(mix(passed+1.0,RAIN_BACK-0.32,fract(c.x*0.37+c.y*0.61)),RAIN_BACK-0.12);
    if(s>=back+0.12)return 1.0;
    if(rain_start_content(from,1.16*L.R,ownA,L.scale)>RAIN_CLEAR)return 1.0;   // no trickle this cycle
    return max(smoothstep(back,back+0.12,s),under?1.0-smoothstep(passed,passed+0.15,s):0.0);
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

// The beads: one per cell at most, with radius at most half a cell and
// wholly inside its own column of cells, so the pixel's column, in this row
// and the nearer of its neighbours, holds every bead at rest that can cover
// it. A bead lives 16 seconds from the moment its cell's turn comes:
// nothing for a while, then it lands, rests, and at the next turn lets go
// and slides straight down off the glass, a small teardrop gathering speed
// on a thin tail. The turns are a fixed round: in each column (its own
// offset h and clock) one row in 16 lets go every second, in an order that
// hops about the column (row*5+h mod 16), so the row a sliding bead could
// have come from is known without a search: of the last two turns (a slide
// lasts under two seconds), the one whose class of rows has a row among the three
// a bead must have rested in to be at this pixel now.
const float RAIN_BEAD_LIFE=16.0,RAIN_BEAD_TURNS=16.0,RAIN_BEAD_TURN=1.0;   // 256 s / 16 s; 16 s / 16
const float RAIN_BEAD_HOP=5.0,RAIN_BEAD_UNHOP=13.0;                          // 5*13 = 1 (mod 16)
const float RAIN_BEAD_GATHER=0.12;                                           // seconds for a sliding bead to gather speed
struct Column { float gx,h,clock,speed; };            // clock: turns since rainTime 0, with the column's own fraction
struct Slide { vec2 c; float r,rest,speed,tail,tau,landed; };   // a sliding bead: centre, radius, the row it rested at, speed,
                                                                // tail length, seconds since it let go, the rainTime it landed
Column rain_column(float gx,uint salt,float t,float scale){
    const vec4 c=rain_rand(rain_key(vec2(gx,3.0),salt+0x77u));
    return Column(gx,floor(c.y*RAIN_BEAD_TURNS),t/RAIN_BEAD_TURN+c.x,(650.0+200.0*c.z)*scale*rain_tune(RAIN_TUNE_SLIDE_SPEED));
}
// The pointer's nudges (glass_rain.h glass_rain_cursor, which mirrors rain_bead to
// find the beads an event took and the drop they made). A bead the pointer
// reaches while it rests is taken: it runs into the event's drop over
// RAIN_NUDGE_MERGE and lands again 2.5-5.5 s later (b.y), growing in as a
// new bead does; one not back by the time it was to let go does not slide.
const float RAIN_NUDGE_MERGE=0.15,RAIN_NUDGE_HOLD=0.35,RAIN_NUDGE_LIFE=8.0,RAIN_NUDGE_RELAND=2.5,RAIN_NUDGE_RELAND_SPAN=3.0;
float rain_segment_distance(vec4 s,vec2 c){
    const vec2 d=s.zw-s.xy;const float l2=dot(d,d);
    return length(c-s.xy-(l2>0.0?clamp(dot(c-s.xy,d)/l2,0.0,1.0):0.0)*d);
}
// How much of the bead (centre c, full radius size, landed at age land) shows
// at age upto, its age now being age (glass_rain_nudge_keep).
float rain_nudge_keep(vec2 c,float size,float land,float age,float delay,float upto){
    float cleared=-1.0,from=land;
    const uint n=min(nudges.count.x,16u);
    for(uint k=0u;k<n;++k){
        const float at=age-mod(q.rainTime-nudges.e[k].info.x,256.0);
        if(at<from || at>=upto || rain_segment_distance(nudges.e[k].seg,c)>nudges.e[k].info.y+size)continue;
        cleared=at;from=at+delay;
    }
    if(cleared<0.0)return 1.0;
    if(upto<from)return 1.0-smoothstep(cleared,cleared+RAIN_NUDGE_MERGE,upto);
    return smoothstep(from,from+0.12,upto);
}
float rain_bead_size(float x,float rMin,float rMax,float tail,float cell){
    return min(mix(rMin,rMax,pow(x,tail))*rain_tune(RAIN_TUNE_SIZE),0.5*cell);
}
// Where a bead of full radius size rests in cell g (a.zw: two random
// numbers): anywhere down the cell, and across it as far as keeps the bead
// wholly inside its own column of cells.
vec2 rain_bead_place(vec2 g,vec4 a,float size,float cell){
    return vec2(g.x*cell+size+a.z*(cell-2.0*size),(g.y+a.w)*cell);
}
// The bead at rest in cell (C.gx, gy).
void rain_bead(inout RainHit best,vec2 p,Column C,float gy,float cell,uint salt,float density,float rMin,float rMax,float tail,
               float clear,float shade,float t){
    const float life=(C.clock-mod(RAIN_BEAD_HOP*gy+C.h,RAIN_BEAD_TURNS))/RAIN_BEAD_TURNS;
    const float cycle=mod(floor(life),16.0),age=fract(life)*RAIN_BEAD_LIFE;
    const vec2 g=vec2(C.gx,gy);
    const uint h=rain_hash(rain_key(g,salt+0x51u+uint(cycle)*0x1000u));
    const vec4 a=rain_bytes(h);
    const float present=smoothstep(a.x,a.x+0.06,density),land=(0.02+0.43*a.y)*RAIN_BEAD_LIFE;
    if(present<=0.0 || age<land)return;
    const vec4 b=rain_bytes(rain_more(h));
    const float size=rain_bead_size(b.x,rMin,rMax,tail,cell)*present;
    float r=size*smoothstep(land,land+0.12,age);
    if(r<0.45)return;
    const vec2 c=rain_bead_place(g,a,size,cell);
    if(dot(p-c,p-c)>3.0*r*r || r<=best.r)return;
    if(nudges.count.x>0u){                              // the pointer took it (rain_nudged), until it lands again
        r*=rain_nudge_keep(c,size,land,age,RAIN_NUDGE_RELAND+RAIN_NUDGE_RELAND_SPAN*b.y,age);
        if(r<0.45 || r<=best.r)return;
    }
    vec2 d=(p-c)/r;
    // Gravity: a round, wider, heavier lower half and a narrower, flatter
    // upper half; 1.15-1.35 times taller than wide, per drop. A faint
    // irregularity (low harmonics of the angle).
    const float sag=1.3+0.2*b.z;                        // lower half's depth (radii)
    const float cap=1.15+0.2*b.w;                       // upper half's height: (sag+cap)/2.12 = 1.16-1.34
    d.y/=d.y>0.0?sag:cap;
    d.x*=1.03-0.09*clamp(d.y,-1.0,1.0);                // narrower towards the top, continuously
    const vec2 n=d/max(length(d),1e-4);
    d*=1.0+0.05*n.x*(4.0*n.x*n.x-3.0)*(b.w-0.5)*2.0;
    rain_take(best,d,length(d),c,r,clear,shade,-size,t-(age-land));   // the lane is asked later (glass_rain)
}
// The bead of column C that has let go and is passing pixel p on its way
// down, if there is one (the larger of two): found here, drawn by rain_water.
void rain_sliders(inout Slide found,vec2 p,Column C,float cell,uint salt,float density,float rMin,float rMax,float tail,float t){
    // The turn (this one or the last) whose class of rows has a row among
    // the three about the place a bead must have rested to be here now.
    float tau=fract(C.clock)*RAIN_BEAD_TURN,n=floor(C.clock);
    float fall=C.speed*tau*tau/(tau+RAIN_BEAD_GATHER);
    float m=mod(floor((p.y-fall)/cell)-mod(RAIN_BEAD_UNHOP*(n-C.h),RAIN_BEAD_TURNS)+1.0,RAIN_BEAD_TURNS);
    if(m>2.5){
        tau+=RAIN_BEAD_TURN;n-=1.0;
        fall=C.speed*tau*tau/(tau+RAIN_BEAD_GATHER);
        m=mod(floor((p.y-fall)/cell)-mod(RAIN_BEAD_UNHOP*(n-C.h),RAIN_BEAD_TURNS)+1.0,RAIN_BEAD_TURNS);
        if(m>2.5)return;
    }
    const vec2 g=vec2(C.gx,floor((p.y-fall)/cell)+1.0-m);
    const float cycle=mod(floor(n/RAIN_BEAD_TURNS)-1.0,16.0);          // the life that ended at that turn
    const uint h=rain_hash(rain_key(g,salt+0x51u+uint(cycle)*0x1000u));
    const vec4 a=rain_bytes(h),b=rain_bytes(rain_more(h));
    const float present=smoothstep(a.x,a.x+0.06,density);
    const float size=rain_bead_size(b.x,rMin,rMax,tail,cell)*present;
    const vec2 rest=rain_bead_place(g,a,size,cell);
    const float up=rest.y+fall-p.y;                     // > 0: the pixel is above the drop's centre
    if(present<=0.0 || up>cell || up<-0.75*cell)return;
    // Gone by two seconds (it is off the glass before that, unless slowed by the tuning);
    // none if the pointer took it and it had not landed again when it was to let go.
    const float r=size*(1.0-smoothstep(1.8,1.98,tau))*(nudges.count.x>0u?
        rain_nudge_keep(rest,size,(0.02+0.43*a.y)*RAIN_BEAD_LIFE,RAIN_BEAD_LIFE+tau,RAIN_NUDGE_RELAND+RAIN_NUDGE_RELAND_SPAN*b.y,RAIN_BEAD_LIFE):1.0);
    // Only a bead that rested on this glass (or partly on it, at its edge:
    // a bead at rest reaches up to a radius and a half from its centre).
    const vec4 glass=rain_glass();const float edge=1.5*r;
    if(r<0.45 || r<=found.r || rest.x<glass.x-edge || rest.x>glass.z+edge || rest.y<glass.y-edge || rest.y>glass.w+edge)return;
    const float speed=C.speed*tau*(tau+2.0*RAIN_BEAD_GATHER)/((tau+RAIN_BEAD_GATHER)*(tau+RAIN_BEAD_GATHER));
    // The tail: a thin line up from the drop, as long as it runs in a
    // tenth of a second (at most a cell, and not above where it rested).
    const float len=min(min(0.1*speed,fall),cell-r-1.0);
    if(abs(p.x-rest.x)>r+1.0 || up>max(len,3.2*r) || up<-1.4*r)return;
    found=Slide(vec2(rest.x,rest.y+fall),r,rest.y,speed,len,tau,t-tau-(0.98-0.43*a.y)*RAIN_BEAD_LIFE);
}
void rain_beads(inout RainHit best,inout Slide slide,vec2 p,float cell,uint salt,float density,float rMin,float rMax,float tail,
                float clear,float shade,float t,float scale){
    if(density<=0.0)return;
    const vec2 f=p/cell,g=floor(f);
    const Column C=rain_column(g.x,salt,t,scale);
    rain_bead(best,p,C,g.y,cell,salt,density,rMin,rMax,tail,clear,shade,t);
    rain_bead(best,p,C,g.y+(fract(f.y)<0.5?-1.0:1.0),cell,salt,density,rMin,rMax,tail,clear,shade,t);
    if(C.speed>0.0)rain_sliders(slide,p,C,cell,salt,density,rMin,rMax,tail,t);
}
// The drops the pointer made: each gathers the beads it took where the
// largest was resting, wobbling (about 7 Hz, gone in a few tenths of a
// second) and pushed a little the way the pointer went, then lets go at
// RAIN_NUDGE_HOLD and slides off the glass like a bead that let go (a
// larger drop a little faster), on the same thin tail (rain_water).
void rain_nudged(inout RainHit best,inout Slide slide,vec2 p,float t,float scale){
    const vec4 glass=rain_glass();
    const uint n=min(nudges.count.x,16u);
    for(uint k=0u;k<n;++k){
        const RainNudge e=nudges.e[k];
        const float tau=mod(t-e.info.x,256.0),edge=1.5*e.drop.z;
        if(tau>RAIN_NUDGE_LIFE || e.drop.z<0.45 || e.drop.x<glass.x-edge || e.drop.x>glass.z+edge ||
           e.drop.y<glass.y-edge || e.drop.y>glass.w+edge)continue;
        const float m=smoothstep(0.0,RAIN_NUDGE_MERGE,tau),r=mix(e.drop.w,e.drop.z,m);
        const vec2 at=mix(e.from.xy,e.drop.xy,m)+vec2(e.info.z*smoothstep(0.0,RAIN_NUDGE_HOLD,tau),0.0);
        const float ts=tau-RAIN_NUDGE_HOLD;
        if(ts<=0.0){
            if(r<=best.r || abs(p.x-at.x)>1.5*r+2.0 || abs(p.y-at.y)>1.5*r+2.0)continue;
            const float w=e.info.w*sin(43.98*tau+6.2831853*e.from.z)*exp(-tau/0.18);
            vec2 d=(p-at)/r;
            d.x/=1.0+w;d.y/=1.0-0.8*w;
            d.y/=d.y>0.0?1.35:1.2;                          // a bead's shape (rain_bead)
            d.x*=1.03-0.09*clamp(d.y,-1.0,1.0);
            rain_take(best,d,length(d),at,r,0.9,1.0);
            continue;
        }
        const float v=(650.0+200.0*e.from.z)*scale*max(rain_tune(RAIN_TUNE_SLIDE_SPEED),0.5)*(1.0+0.25*smoothstep(6.0*scale,14.0*scale,r));
        const float fall=v*ts*ts/(ts+RAIN_BEAD_GATHER),rr=r*(1.0-smoothstep(1.8,1.98,ts));
        const float speed=v*ts*(ts+2.0*RAIN_BEAD_GATHER)/((ts+RAIN_BEAD_GATHER)*(ts+RAIN_BEAD_GATHER));
        const vec2 c=vec2(at.x,at.y+fall);
        const float len=min(0.1*speed,fall),up=c.y-p.y;
        if(rr<0.45 || rr<=slide.r || abs(p.x-c.x)>rr+1.0 || up>max(len,3.2*rr) || up<-1.4*rr)continue;
        slide=Slide(c,rr,at.y,speed,len,ts,t-ts);
    }
}
// The mist: a micro-bead (1-2 px) per cell at most, well inside it, coming
// and going in place over 16 seconds.
void rain_mist(inout RainHit best,vec2 p,float cell,float density,float t,float scale){
    if(density<=0.0)return;
    const vec2 g=floor(p/cell);
    const float life=t/16.0+fract(dot(g,vec2(0.6180340,0.3247180)));   // each cell at its own time (a spread, no hash)
    const float cycle=mod(floor(life),16.0),age=fract(life);
    const uint h=rain_hash(rain_key(g,0x62u+uint(cycle)*0x1000u));
    const vec4 a=rain_bytes(h);
    const float present=smoothstep(a.x,a.x+0.06,density);
    if(present<=0.0)return;
    const vec4 b=rain_bytes(rain_more(h));
    const float r=mix(0.5,1.0,b.x)*scale*present*smoothstep(0.0,0.02,age)*(1.0-smoothstep(0.55+0.3*b.y,1.0,age));
    if(r<0.45)return;
    const vec2 c=(g+a.zw)*cell,d=(p-c)/r;
    rain_take(best,d,length(d),c,r,0.22,0.0);
}

// All the moving water at pixel p: one running drop and one film. They are
// the lane's where the lane's water reaches this pixel (one thing runs in a
// lane at a time: the runner, then in some lanes the follower, a small fast
// drop on a thin tail that starts where the runner did once the runner has
// left the glass); otherwise the bead that is sliding past (S), a small
// teardrop on its thin tail. Nothing comes out from under text: the lane's
// water is drawn only if the place it began was clear of content, and a
// sliding bead that was hidden at rest stays so (began: the share of it
// that was, for glass_rain).
void rain_water(inout RainHit best,vec2 p,Lane L,float reach,Slide S,float ownA,float scale,out float began){
    began=0.0;
    // The sliding bead, if any.
    const float up=S.c.y-p.y;
    vec2 c=S.c,from=vec2(S.c.x,S.rest),fc=S.c;
    float cx=S.c.x,fx=S.c.x,r=S.r,stretch=smoothstep(40.0*scale,400.0*scale,S.speed),kind=9.0,when=S.rest,fwhen=S.rest,
          hw=up>0.0 && up<S.tail?0.55*S.r*(1.0-up/S.tail):0.0,fshade=1.5,clearR=S.r;
    // Nothing of the trickle is above the place it began (its tail is at most 3.5 R long).
    if(abs(p.x-L.x0)<reach && L.s>=L.land && p.y>=L.y0-4.0*L.R){
        const float wx=rain_lane_x(L,p.y),want=p.y-L.y0;
        const float gone=1.0-smoothstep(7.6,7.95,L.s);     // the cycle's end: nothing is left over (only the tuning can make it matter)
        const bool streak=L.s>L.ts;
        // The running drop: the follower, or the runner, which lands as a
        // bead and swells until it breaks away.
        float y,lr,ls=1.0;
        if(streak){
            y=L.y0+rain_follow(L,L.s-L.ts);lr=L.sr*smoothstep(0.0,0.12,L.s-L.ts)*gone;
        }else{
            float speed;
            y=L.y0+rain_travel(L,L.s,speed);
            lr=L.R*smoothstep(L.land,L.land+0.15,L.s)*mix(0.6,1.0,smoothstep(L.land,L.start,L.s))*gone;
            ls=smoothstep(40.0*scale,500.0*scale,speed);
        }
        // Nothing is further than the runner's width from the channel at this row and from the drop.
        const float hx=rain_lane_x(L,y),wide=L.R+1.5*scale;
        if(p.x>=min(wx,hx)-wide && p.x<=max(wx,hx)+wide){
            // What the runner left at this row: the wet film, rounded off
            // where the run began and breaking up at a time that varies
            // along the channel; or, once the follower has been here, its
            // tail, lit like the thin tail of a bead.
            const float passed=rain_passed(L,want);
            float lhw=0.0,lshade=1.0,lwhen=passed;
            if(streak){
                if(p.y<y && want>0.0){
                    const float tau=0.5*(want+sqrt(want*want+4.0*want*RAIN_FOLLOW*L.tv))/L.tv;   // when it passed this row
                    lhw=(0.6*L.sr+0.4*scale)*sqrt(min(want/max(L.sr,1e-3),1.0))*
                        (1.0-smoothstep(0.03,0.35*rain_tune(RAIN_TUNE_FILM),L.s-L.ts-tau))*gone;
                    lshade=1.5;lwhen=L.ts+tau;
                }
            }else if(passed>=0.0 && passed<=L.s && p.y<=y){
                const float breakup=(0.25+0.22*(1.0+sin(want*0.19/scale+L.wp.y)))*rain_tune(RAIN_TUNE_FILM),wet=0.42*L.R+0.5*scale*L.present;
                lhw=wet*sqrt(min(want/max(wet,1e-3),1.0))*(1.0-smoothstep(breakup,breakup+0.3*rain_tune(RAIN_TUNE_FILM),L.s-passed))*gone;
            }
            // The lane's water takes this pixel from a sliding bead where its drop or film is.
            if((p.y>y-3.6*lr && p.y<y+1.4*lr) || abs(p.x-wx)<lhw+1.0){
                c=vec2(hx,y);cx=streak?wx:mix(hx,wx,smoothstep(0.0,0.5*L.R,y-L.y0));   // once it has left its place the runner leans into the channel (rain_head)
                r=lr;stretch=ls;kind=streak?2.0:1.0;when=L.s;
                hw=lhw;fx=wx;fc=vec2(wx,p.y);fshade=lshade;fwhen=lwhen;
                from=vec2(rain_lane_x(L,L.y0),L.y0);clearR=1.16*L.R;
            }
        }
    }
    if(r<=0.0)return;
    const float start=rain_start_content(from,clearR,ownA,scale);
    if(kind<8.5){
        if(start>RAIN_CLEAR)return;
    }else began=smoothstep(RAIN_CLEAR,0.4,start);
    rain_head(best,p,c,cx,hw,fshade,r,stretch,kind,when);
    if(hw>0.3*scale && rain_tune(RAIN_TUNE_FILM)>0.0)rain_take(best,vec2((p.x-fx)/hw,0.3),abs(p.x-fx)/hw,fc,hw,0.55,fshade,kind>8.5?10.0:kind+2.0,fwhen);
}

// The plain glass tint around a layer pixel: the nearby texel of lowest
// nonzero alpha (straight colour, alpha). Content is drawn over the tint in
// the same layer, so a pixel of alpha a is content of alpha (a-ta)/(1-ta).
vec4 rain_tint(ivec2 pixel,vec4 own){
    if((q.mode&CLIENT_BODY)!=0u)return own;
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
    if((q.mode&CLIENT_BODY)!=0u)return 0.0;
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
// The same rule for water that moves, as a share hidden, 0-1. A runner that
// hid only while it touched content would blink in the gaps between rows of
// text, so it is hidden by what it touches over 0.1 s either side of now:
// wholly while it touches, two thirds 50 ms before or after, a third at
// 100 ms. It is gone before it reaches the content, comes back over about
// 150 ms once it is clear, and stays hidden through a gap it crosses faster
// than that. kind: the hit's mover; at: the drop's centre and r its disk (the
// caller has tested it in full where it is now, unless it is a film: then
// film is the film's half-width, hidden as its runner was when it laid that
// part and by what is beside the film itself). The lane's water is placed
// exactly at each time; a sliding bead (when: the row it rested at) by the
// speed it has reached.
float rain_mover_content(Lane L,float kind,float film,float when,vec2 at,float r,float ta,float scale){
    const bool slider=kind>8.5,streak=kind==2.0 || kind==4.0 || kind==6.0;
    float m=0.0,slide=0.0;
    if(slider){
        const float v=750.0*scale*rain_tune(RAIN_TUNE_SLIDE_SPEED),d=max(at.y-when,0.0);
        const float tau=0.5*(d+sqrt(d*d+4.0*RAIN_BEAD_GATHER*v*d))/v;   // v tau^2/(tau+gather) = d
        slide=v*tau*(tau+2.0*RAIN_BEAD_GATHER)/((tau+RAIN_BEAD_GATHER)*(tau+RAIN_BEAD_GATHER));
    }
    for(int i=-2;i<=2;++i){
        if(i==0 && film<0.0)continue;
        const float s=when+0.05*float(i);
        float speed;
        const float y=slider?at.y+slide*0.05*float(i):L.y0+(streak?rain_follow(L,s-L.ts):rain_travel(L,s,speed));
        const float hit=rain_near_content(vec2(slider?at.x:rain_lane_x(L,y),y),i==0?film:r,ta,scale);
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
    const float I=clamp(q.rainIntensity,0.0,1.0),t=q.rainTime;
    const float height=2.0/q.invHalf.y,scale=max(1.0,height/1080.0);
    const vec2 p=gl_FragCoord.xy;
    // The trickles: a lane in sixteen has one in the lightest rain (rare,
    // but there to be seen), one in five at 0.3, six in ten at 0.7 and every
    // lane when it pours, each cycle of 8 s; a follower in three of ten of
    // those in light rain, nine of ten in heavy.
    const float trickles=smoothstep(0.03,0.12,I)*(0.06+0.94*I*sqrt(I))*rain_tune(RAIN_TUNE_RUNNERS);
    RainHit best=RainHit(vec2(0.0),0.0,vec2(0.0),0.0,0.0,0.0,0.0,0.0);
    rain_mist(best,p,12.0*scale,0.6*I*rain_tune(RAIN_TUNE_MIST),t,scale);
    float began=0.0;
    Lane L=Lane(0.0,scale,0.0,0.0,0.0,0.0,0.0,0.0,0.0,0.0,0.0,1.0,1.0,0.0,0.0,1.0,99.0,1.0,0.0,vec2(0.0));
    if((q.mode&RAIN_MIST_ONLY)==0u){
        const float beads=rain_tune(RAIN_TUNE_BEADS);
        Slide slide=Slide(vec2(0.0),0.0,0.0,0.0,0.0,0.0,0.0);
        rain_beads(best,slide,p,22.0*scale,0x23u,0.95*pow(I,1.8)*beads,2.0*scale,6.0*scale,2.4,0.85,1.0,t,scale); // 4-12 px
        rain_beads(best,slide,p,64.0*scale,0x37u,0.6*pow(I,2.5)*beads,7.0*scale,12.0*scale,1.6,0.9,1.0,t,scale);   // 14-24 px
        float reach=0.0;
        if(trickles>0.0)L=rain_lane(p.x,scale,trickles,(0.3+0.6*I)*rain_tune(RAIN_TUNE_STREAKS),t,reach);
        // The beads at rest are found without the lane; its runner takes the
        // one on top, if it has touched it (asked once here, not for every bead).
        if(best.mover<0.0){
            const float left=rain_left(L,L.s,best.c,best.r,best.when,own.a);
            if(left<1.0){
                best.r*=left;best.d/=max(left,1e-3);best.l/=max(left,1e-3);
                if(best.r<0.45 || rain_cover(best.l,best.r)<=0.0)best.r=0.0;
            }
            best.mover=0.0;
        }
        // A bead slides only if it was there to let go (the cycle time then is
        // before this cycle only for a bead no runner had: RAIN_BACK).
        if(slide.r>0.0 && L.s>=slide.tau){
            slide.r*=rain_left(L,L.s-slide.tau,vec2(slide.c.x,slide.rest),slide.r,slide.landed,own.a);
            if(slide.r<0.45)slide.r=0.0;
        }
        if(nudges.count.x>0u)rain_nudged(best,slide,p,t,scale);
        rain_water(best,p,L,reach,slide,own.a,scale,began);
    }
    if(best.r<=0.0)return c;
    const float cov=rain_cover(best.l,best.r);
    const vec4 tint=rain_tint(ivec2(p),own);
    const bool body=(q.mode&CLIENT_BODY)!=0u;
    const float ac=body?0.0:rain_content(own.a,tint.a);
    if(ac>=1.0)return c;
    // The water sits behind the content: drops touching text or icons fade
    // out whole (a running drop by its largest disk, so its swelling changes
    // nothing), and moving water also fades as it nears them.
    const bool mover=best.mover>0.5,film=best.mover==3.0 || best.mover==4.0,slider=best.mover>8.5;
    const float disk=slider?max(best.r,3.0*scale):mover?(best.mover==2.0 || best.mover==6.0?L.sr:1.16*L.R):best.r;
    float hidden=film?0.0:smoothstep(RAIN_CLEAR,0.4,rain_drop_content(best.c,disk,tint.a,scale));
    if(!body && mover && hidden<1.0 && rain_tune(RAIN_TUNE_FADE)>0.0)
        hidden=max(hidden,rain_mover_content(L,best.mover,film?best.r:-1.0,best.when,best.c,film?(best.mover==4.0?L.sr:1.16*L.R):disk,tint.a,scale));
    // A bead that lets go is at first as visible as it was at rest: just
    // above content it goes behind it over its first twelve pixels of fall
    // (about 150 ms) rather than vanishing at once, and one that was hidden
    // at rest fades away altogether as it leaves (it never comes out).
    float keep=1.0-ac;
    if(slider){
        const float fall=best.c.y-best.when;
        hidden=max(hidden*smoothstep(0.0,12.0*scale,fall),began);
        keep*=1.0-began*smoothstep(0.0,60.0*scale,fall);
    }
    keep*=1.0-0.85*hidden;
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
        // left (not on films and tails), and a faint caustic crescent just
        // inside the lower right rim.
        const float big=smoothstep(2.5,6.0,best.r);
        const vec2 h=best.d-vec2(-0.32,-0.42);
        g+=vec3(1.0,0.99,0.96)*best.shade*cov*big*(best.mover<2.5 || best.mover==9.0?0.8*rain_tune(RAIN_TUNE_GLINT):0.0)*exp(-90.0*dot(h,h));
        const float crescent=smoothstep(0.55,0.8,best.l)*(1.0-smoothstep(0.82,0.95,best.l))*
                             clamp(dot(normalize(best.d+1e-4),vec2(0.55,0.83)),0.0,1.0);
        g+=(0.10+0.6*G)*best.shade*cov*smoothstep(1.5,4.0,best.r)*0.7*crescent;
        // The thin tails (shade > 1) are too small for a rim: darker at the
        // upper left and lit at the lower right instead.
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
    const bool body=(q.mode&CLIENT_BODY)!=0u;
    if(body)s.a=q.opacity;
    const uint op=body?255u:q.opacity;
    if((q.mode&READ_DESTINATION)!=0u){
        uvec4 r=s;
#ifdef BROOK_QUAD_BLUR
        const bool glass=body || (s.a!=0u && op!=0u);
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
