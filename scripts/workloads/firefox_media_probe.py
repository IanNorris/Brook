"""Guest-side: open one page in a private Firefox profile; report compositing and video health.

Usage (on Brook, uid 1000):
  python3 firefox_media_probe.py WORK WRAPPER URL [seconds]

Launches Firefox through WRAPPER with a private profile (BROOK_FIREFOX_PROFILE) and Marionette.
Reads the about:support graphics data first (layer manager type: "WebRender" or
"WebRender (Software)", adapter, feature status and decision log, and any gfx failure log).
Then it loads URL and, every two seconds, samples the page's <video> element
(currentTime, getVideoPlaybackQuality, readyState, the player error overlay text) plus
requestAnimationFrame intervals. A consent interstitial is dismissed with "Reject all" only.
Writes WORK/result.json and prints one FIREFOX_MEDIA_RESULT JSON line.
"""
import json, os, socket, subprocess, sys, time
from pathlib import Path


class Marionette:
    def __init__(self, port=2828):
        end = time.monotonic() + 60
        while True:
            try:
                self.s = socket.create_connection(('127.0.0.1', port), timeout=60); break
            except OSError:
                if time.monotonic() > end: raise
                time.sleep(0.5)
        self.f = self.s.makefile('rb'); self.read(); self.seq = 0

    def read(self):
        n = b''
        while (c := self.f.read(1)) != b':':
            if not c: raise EOFError('Marionette closed')
            n += c
        return json.loads(self.f.read(int(n)))

    def call(self, name, **params):
        self.seq += 1
        body = json.dumps([0, self.seq, name, params]).encode()
        self.s.sendall(str(len(body)).encode() + b':' + body)
        while True:
            m = self.read()
            if m[1] == self.seq:
                if m[2]: raise RuntimeError(str(m[2])[:300])
                return m[3]

    def js(self, script):
        return self.call('WebDriver:ExecuteScript', script=script, args=[]).get('value')


CHROME = """const g=Cc['@mozilla.org/gfx/info;1'].getService(Ci.nsIGfxInfo);
const w=Services.wm.getMostRecentWindow('navigator:browser');
let features={};try{features=g.getFeatures();}catch(e){features={error:String(e)};}
let log={};try{log=g.getFeatureLog();}catch(e){}
let failures=[];try{failures=g.getFailures({},{}) ;}catch(e){}
const prefs={};for(const p of ['gfx.webrender.software','gfx.webrender.all','widget.dmabuf.force-enabled',
 'media.ffmpeg.vaapi.enabled','media.hardware-video-decoding.enabled','layers.acceleration.disabled']){
 try{prefs[p]=Services.prefs.getPrefType(p)?String(Services.prefs.getBoolPref(p)):null;}catch(e){prefs[p]='?';}}
return {layerManager:w?w.windowUtils.layerManagerType:null, webrender:w?w.windowUtils.layerManagerRemote:null,
 adapter:g.adapterDescription, vendor:g.adapterVendorID, device:g.adapterDeviceID, driver:g.adapterDriver,
 driverVendor:g.adapterDriverVendor, version:g.adapterDriverVersion, windowProtocol:g.windowProtocol,
 desktopEnvironment:g.desktopEnvironment, features:features, log:log, failures:failures, prefs:prefs};"""

SAMPLE = r"""
if(!window.__rafs){window.__rafs=[];const f=n=>{window.__rafs.push(n);requestAnimationFrame(f);};requestAnimationFrame(f);}
const btn=[...document.querySelectorAll('button')].find(x=>/reject all/i.test(x.innerText||x.ariaLabel||''));
if(btn)btn.click();
const v=document.querySelector('video');
const err=document.querySelector('.ytp-error, .ytp-error-content-wrap-reason');
const t=window.__rafs.splice(0);const d=t.slice(1).map((x,i)=>x-t[i]).sort((a,b)=>a-b);
const q=p=>d.length?d[Math.floor(p*(d.length-1))]:null;
const r={url:location.href.slice(0,100),overlay:err?err.innerText.slice(0,200):null,raf:{n:t.length,p50:q(.5),p90:q(.9),p99:q(.99)}};
if(v){if(v.paused&&v.currentTime===0)v.play().catch(()=>{});
 const pq=v.getVideoPlaybackQuality?v.getVideoPlaybackQuality():{};
 Object.assign(r,{ct:v.currentTime,paused:v.paused,rs:v.readyState,w:v.videoWidth,h:v.videoHeight,
  err:v.error?{code:v.error.code,msg:v.error.message}:null,dropped:pq.droppedVideoFrames,total:pq.totalVideoFrames,
  mozPainted:v.mozPaintedFrames,mozPresented:v.mozPresentedFrames,mozDecoded:v.mozDecodedFrames,
  buf:v.buffered.length?[v.buffered.start(0),v.buffered.end(v.buffered.length-1)]:null});
 try{const p=document.querySelector('#movie_player');if(p&&p.getStatsForNerds){const s=p.getStatsForNerds();
  r.nerds={codecs:s.codecs,res:s.resolution,dropped:s.dropped_frames,buffer:s.buffer_health_seconds};}}catch(e){}}
return r;"""


def main():
    work, wrapper, url = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
    secs = float(sys.argv[4]) if len(sys.argv) > 4 else 60
    work.mkdir(parents=True, exist_ok=True)
    # A private profile, so the user's Firefox profile and lock are never touched.
    env = dict(os.environ, BROOK_FIREFOX_PROFILE=str(work / 'firefox-profile'))
    prof = work / 'firefox-profile'
    prof.mkdir(exist_ok=True)
    (prof / 'user.js').write_text('\n'.join([
        'user_pref("browser.shell.checkDefaultBrowser", false);',
        'user_pref("browser.startup.page", 0);',
        'user_pref("datareporting.policy.dataSubmissionPolicyBypassNotification", true);',
        'user_pref("media.autoplay.default", 0);',
        'user_pref("media.autoplay.blocking_policy", 0);',
        'user_pref("browser.aboutwelcome.enabled", false);',
        'user_pref("trailhead.firstrun.didSeeAboutWelcome", true);',
        # Extra prefs for A/B runs, e.g. 'user_pref("network.http.http3.enable", false);'
        *[line for line in os.environ.get('BROOK_PROBE_PREFS', '').split('\n') if line.strip()], '']))
    result = {'wrapper': wrapper, 'url': url, 'samples': []}
    with (work / 'browser.log').open('w') as log:
        proc = subprocess.Popen([wrapper, '--marionette', '-remote-allow-system-access', '--new-window', 'about:blank'],
                                stdout=log, stderr=log, env=env)
        try:
            m = Marionette()
            # A fresh profile has not fetched intermediate certificates yet and
            # Marionette reports that as an insecure certificate; this probe
            # measures rendering, so accept it (the result records the fact).
            m.call('WebDriver:NewSession', capabilities={'acceptInsecureCerts': True})
            m.call('Marionette:SetContext', value='chrome')
            result['gfx'] = m.js(CHROME)
            m.call('Marionette:SetContext', value='content')
            m.call('WebDriver:SetTimeouts', pageLoad=60000, script=30000)
            t0 = time.monotonic()
            try:
                m.call('WebDriver:Navigate', url=url)
            except RuntimeError as e:
                result['navigate_error'] = str(e)[:200]
            while time.monotonic() - t0 < secs:
                time.sleep(2)
                try:
                    s = m.js(SAMPLE)
                except (RuntimeError, OSError) as e:
                    s = {'eval_error': str(e)[:200]}
                s['wall'] = round(time.monotonic() - t0, 1)
                result['samples'].append(s)
            m.call('Marionette:SetContext', value='chrome')
            result['gfx_after'] = {k: v for k, v in (m.js(CHROME) or {}).items() if k in ('layerManager', 'failures')}
            try: m.call('Marionette:Quit', flags=['eForceQuit'])
            except Exception: pass
        except Exception as e:
            result['error'] = repr(e)[:300]
        finally:
            try: proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                proc.terminate()
                try: proc.wait(timeout=10)
                except subprocess.TimeoutExpired: proc.kill(); proc.wait()
            result['exit'] = proc.returncode
    (work / 'result.json').write_text(json.dumps(result, indent=1))
    print('FIREFOX_MEDIA_RESULT ' + json.dumps(result), flush=True)


if __name__ == '__main__':
    main()
