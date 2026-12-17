#include <atomic>
#include "pico_uart.h"
#include "wifi_credentials.h"
#include <esp_partition.h>
#include <esp_heap_caps.h>
#include <Arduino.h>
#include <Adafruit_NeoPixel.h>

Adafruit_NeoPixel matrix(256,-1,NEO_GRB+NEO_KHZ800);
// Physical panel: columns alternate top-to-bottom and bottom-to-top.
constexpr uint16_t pixelIndex(uint8_t x, uint8_t y) {
  return uint16_t(x) * 8 + ((x & 1) ? 7 - y : y);
}
// Keep the underlying scene in the NeoPixel buffer during the PTT overlay.
constexpr int PTT_PIN=21, MIC_PIN=1;
bool listening=false;
bool voiceEnabled=true, voiceOrb=true;
// The display task owns the physical output after startup. Dashboard requests
// can take time, so neither animation nor button polling runs in loop().
Adafruit_NeoPixel panel(256,13,NEO_GRB+NEO_KHZ800);
static std::atomic<bool> listeningState{false}, pttEnabled{true}, orbEnabled{true}, singlePress{false};
static QueueHandle_t sceneQueue=nullptr;
static std::atomic<bool> splashRunning{false};
static uint8_t bootSplashLevel=0;
void playStartupBattery();
struct SceneFrame { uint8_t pixels[256*3]; };
void showScene(){
  if(!sceneQueue){
    memcpy(panel.getPixels(),matrix.getPixels(),256*3);
    panel.show();
    return;
  }
  SceneFrame frame;
  memcpy(frame.pixels,matrix.getPixels(),sizeof frame.pixels);
  xQueueOverwrite(sceneQueue,&frame);
}
#include "offline_speech.h"
static std::atomic<bool> speechProcessing{false};
TaskHandle_t audioTask=nullptr;
constexpr size_t AudioCapacity=16000*3;
static uint16_t *audioSamples=nullptr;
static std::atomic<bool> captureAudio{false}, audioSessionBusy{false};
static std::atomic<uint32_t> micTestUntil{0};
static std::atomic<unsigned> micLevel{0};
// Latest completed PTT attempt; copied atomically as a single snapshot.
struct VoiceAttempt {
  unsigned sequence=0, samples=0;
  int command=0;
  bool ready=false;
  float confidence=-1;
  char phrase[49]{};
};
static VoiceAttempt voiceAttempt;
static portMUX_TYPE voiceAttemptMux=portMUX_INITIALIZER_UNLOCKED;
void captureSpeech(void*){
  for(;;){
    ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    // Use the same ADC worker as PTT. PTT always takes priority.
    while(!captureAudio.load()){
      const uint32_t until=micTestUntil.load();
      if(!until || int32_t(until-millis())<=0)break;
      unsigned lo=4095, hi=0;
      for(unsigned i=0;i<100 && !captureAudio.load() && micTestUntil.load();++i){
        const unsigned value=analogRead(MIC_PIN);
        if(value<lo)lo=value;
        if(value>hi)hi=value;
        delayMicroseconds(350);
        if(i%20==19)vTaskDelay(1);
      }
      micLevel.store(hi>=lo?hi-lo:0);
    }
    if(!captureAudio.load()){audioSessionBusy.store(false);continue;}
    size_t count=0;
    unsigned low=4095, high=0;
    uint32_t next=micros();
    while(captureAudio.load()){
      if(count==AudioCapacity){vTaskDelay(1);continue;}
      uint32_t now=micros();
      if(int32_t(now-next)<0){delayMicroseconds(8);continue;}
      // Skip missed deadlines rather than taking a burst of duplicate samples.
      next=(now-next>63)?now+63:next+63;
      unsigned sample=analogRead(MIC_PIN);
      audioSamples[count++]=sample;
      if(sample<low)low=sample;
      if(sample>high)high=sample;
      if((count%128)==0)vTaskDelay(1);
    }
    Serial.printf("PTT: %u samples, peak-to-peak %u ADC counts%s\n",
      unsigned(count),count?high-low:0,count==AudioCapacity?" (buffer full)":"");
    speechProcessing.store(true);
    VoiceAttempt attempt;
    attempt.samples=count;
    if(speech::lock && xSemaphoreTake(speech::lock,portMAX_DELAY)==pdTRUE){
      attempt.ready=speech::model!=nullptr;
      attempt.command=speech::recognize(audioSamples,count,attempt.confidence);
      if(attempt.command>=1 && attempt.command<=5)
        speech::phrases[attempt.command-1].toCharArray(attempt.phrase,sizeof attempt.phrase);
      speech::result.store(attempt.command);
      xSemaphoreGive(speech::lock);
    }
    portENTER_CRITICAL(&voiceAttemptMux);
    attempt.sequence=voiceAttempt.sequence+1;
    voiceAttempt=attempt;
    portEXIT_CRITICAL(&voiceAttemptMux);
    speechProcessing.store(false);
    memset(audioSamples,0,count*sizeof(audioSamples[0]));
    audioSessionBusy.store(false);
  }
}
void paintOrb(uint32_t elapsed){
  const float rotation=(elapsed%1200)*(6.2831853f/1200);
  const float lightX=cosf(rotation), lightY=sinf(rotation);
  panel.clear();
  for(int y=0;y<8;++y)for(int x=12;x<20;++x){
    int dx=2*x-31,dy=2*y-7;
    if(dx*dx+dy*dy>54)continue;
    float angle=atan2f(dy,dx);
    uint16_t hue=uint16_t(int((angle-rotation+6.2831853f)*10430.0f));
    const float facing=(dx*lightX+dy*lightY)/7.5f;
    const uint8_t value=16+uint8_t(56*fmaxf(0,facing));
    panel.setPixelColor(pixelIndex(x,y),panel.ColorHSV(hue,255,value));
  }
  panel.show();
}
void runPttDisplay(void*){
  if(bootSplashLevel) playStartupBattery();
  splashRunning.store(false);
  bool raw=false, stable=false, active=false, previousOverlay=false;
  bool timed=false;
  uint32_t changedAt=0, started=0, drawnAt=0;
  SceneFrame scene{};
  for(;;){
    const uint32_t now=millis();
    const bool pressed=digitalRead(PTT_PIN)==LOW;
    if(pressed!=raw){raw=pressed;changedAt=now;}
    bool next=active;
    if(raw!=stable && now-changedAt>=20){
      stable=raw;
      if(stable){
        if(active && !timed)next=false;
        else if(!active && !audioSessionBusy.load())next=true;
      }
    }
    if(active && timed && now-started>=3000)next=false;
    next=next && pttEnabled.load();
    if(next!=active){
      active=next;
      listeningState.store(active);
      if(active){timed=singlePress.load();audioSessionBusy.store(true);}
      captureAudio.store(active);
      if(active){started=now;if(audioTask)xTaskNotifyGive(audioTask);}
    }
    const bool updated=xQueueReceive(sceneQueue,&scene,0)==pdTRUE;
    const bool overlay=active && orbEnabled.load();
    if(overlay){
      if(!previousOverlay || now-drawnAt>=40){drawnAt=now;paintOrb(now-started);}
    }else if(updated || previousOverlay){
      memcpy(panel.getPixels(),scene.pixels,sizeof scene.pixels);
      panel.show();
    }
    previousOverlay=overlay;
    vTaskDelay(pdMS_TO_TICKS(5)+1);
  }
}
#include <WiFi.h>
#include <ESPmDNS.h>
#include <WebServer.h>
#include <Preferences.h>
#include <esp_system.h>

WebServer web(80);
Preferences store;
String admin, session, apName, apKey;
unsigned long lastUse, lastAttempt;
String makeToken(unsigned bytes) {
  String s;
  while(bytes--) { char b[3]; snprintf(b,sizeof b,"%02x",unsigned(esp_random() & 255)); s += b; }
  return s;
}
String escape(const String& s) {
  String r;
  for(char c : s) switch(c) {
    case '&': r += "&amp;"; break; case '<': r += "&lt;"; break;
    case '>': r += "&gt;"; break; case '"': r += "&quot;"; break;
    case '\'': r += "&#39;"; break; default: r += c;
  }
  return r;
}
void page(const String& body, int status=200, bool gear=false) {
  web.sendHeader("Cache-Control","no-store");
  web.sendHeader("X-Frame-Options","DENY");
  web.send(status,"text/html; charset=utf-8",String(R"HTML(<!doctype html><html lang=en><meta name=viewport content="width=device-width,initial-scale=1"><title>G-SMART Dashboard</title>
<script>try{const t=localStorage.getItem('theme');if(t)document.documentElement.dataset.theme=t}catch(e){}</script><style>
:root{color-scheme:light;--bg:#edf2fa;--card:#fff;--ink:#17253d;--line:#c1cbe0;--accent:#124d9d;--button:#dceafe}
:root[data-theme=dark]{color-scheme:dark;--bg:#101627;--card:#1c2741;--ink:#e7eefc;--line:#536b91;--accent:#a6dcff;--button:#25395c}
*{box-sizing:border-box}body{color:var(--ink);background:var(--bg);font:16px system-ui;margin:0 auto;padding:1rem;max-width:76rem}header,.layout{display:flex;gap:1rem}header{justify-content:space-between;align-items:center;border-bottom:1px solid var(--line);margin-bottom:1rem}header button{flex-shrink:0}header h1{font-size:clamp(1rem,4vw,1.5rem);margin:0}main{flex:1;min-width:0}section,nav{background:var(--card);border:1px solid var(--line);border-radius:18px;padding:1rem;margin-bottom:1rem}nav{width:11rem;align-self:flex-start}nav a{display:block;padding:.65rem;border-radius:8px;text-decoration:none}nav a[aria-current]{background:var(--button);font-weight:700}h2{margin-top:0}input,select,button{display:block;margin:.5rem 0 1rem;padding:.65rem;border-radius:9px;border:1px solid var(--line);font:inherit;color:var(--ink)}input,select{width:100%;background:var(--bg)}input[type=color]{width:5rem;height:3rem;padding:.25rem}button{background:var(--button);cursor:pointer}button:disabled{opacity:.55;cursor:default}a{color:var(--accent)}nav{flex:none;width:clamp(7rem,24vw,12rem);padding:.45rem;transition:width .18s ease}nav.compact{width:3.25rem}nav.compact .tab-label{display:none}nav a{display:flex;align-items:center;gap:.5rem;padding:.55rem .35rem;overflow-wrap:anywhere}nav button{margin:.2rem auto .5rem;padding:.35rem .55rem}header button{margin:.4rem 0}section{box-shadow:0 6px 20px #0001}#theme .sun,:root[data-theme=dark] #theme .moon{display:none}:root[data-theme=dark] #theme .sun{display:inline}.matrix-heading{display:flex;align-items:center;flex-wrap:wrap;gap:.4rem .75rem}.matrix-heading h2{margin:0}.matrix-heading select{width:auto;max-width:100%;margin:0;padding:.3rem .45rem;font-size:.875rem}#previewToggle{font-size:.85rem;padding:.35rem .65rem}#preview{margin:0}#pixels{display:grid;grid-template-columns:repeat(32,minmax(0,1fr));gap:clamp(1px,.35vw,4px);padding:8px;background:#101318;border-radius:10px}#pixels i{aspect-ratio:1;border-radius:50%;background:var(--pixel,#2b3038)}#preview figcaption{font-size:.85rem;margin-top:.4rem}@media(max-width:620px){body{padding:.5rem}.layout{gap:.5rem}section{padding:.75rem}}
.header-actions,.settings-tabs{display:flex;flex-wrap:wrap;align-items:center;gap:.5rem}.header-actions a,.settings-tabs a{padding:.55rem;border:1px solid var(--line);border-radius:9px;text-decoration:none}.settings-tabs a[aria-current]{background:var(--button);font-weight:bold}.settings-tabs{margin-bottom:1rem}

body{max-width:none;padding:0;font-size:15px;min-height:100vh}
body:has(#sidebar){display:grid;grid-template-columns:auto minmax(0,1fr);grid-template-rows:auto 1fr;align-content:start}
.layout{display:contents}
header{grid-column:2;grid-row:1;background:var(--card);margin:0;padding:.55rem clamp(.75rem,3vw,2rem);min-height:3.65rem}
header button{margin:0}header h1{letter-spacing:-.025em}
main{grid-column:2;grid-row:2;width:100%;max-width:75rem;margin-inline:auto;padding:clamp(.65rem,3vw,2rem)}
body>section{max-width:28rem;margin:clamp(1rem,6vw,4rem) auto;width:calc(100% - 2rem)}
section{border-radius:14px;box-shadow:0 2px 8px #0001}
#sidebar{grid-column:1;grid-row:1 / span 2;position:sticky;top:0;align-self:start;height:100vh;height:100dvh;overflow:auto;border:0;border-radius:0;margin:0;width:12rem;padding:.5rem;color:#edf3ff;background:#192337;transition:none}
#sidebar.user-toggled{transition:width .2s ease}
#sidebar.compact{width:3.5rem}
#tabs{display:grid;gap:.3rem}
#sidebar a,#sidebar button{display:flex;align-items:center;gap:.6rem;min-height:2.65rem;width:100%;padding:.4rem .55rem;color:inherit;border-radius:8px;text-align:left}
#sidebar a:hover,#sidebar button:hover{background:#2b3b56}
#sidebar a[aria-current]{background:#344a70;color:#fff}
#sidebar button{margin:0 0 .7rem;background:transparent;border-color:#52617a;font-weight:650}
#sidebar .nav-icon{font-size:1.25rem;line-height:1;flex:none}
#sidebar.compact a,#sidebar.compact button{justify-content:center;padding-inline:0}
@media(max-width:540px){#sidebar:not(.compact){position:fixed;inset:0 auto 0 0;z-index:10;box-shadow:0 0 0 100vmax #0006}body:has(#sidebar){grid-template-columns:3.5rem minmax(0,1fr)}}
@media(prefers-reduced-motion:reduce){#sidebar.user-toggled{transition:none}}
</style><header><h1>G-SMART Dashboard</h1><div class=header-actions><button type=button id=theme aria-label="Toggle light or dark mode" onclick="const d=document.documentElement; const t=d.dataset.theme==='dark'?'light':'dark';d.dataset.theme=t;try{localStorage.setItem('theme',t)}catch(e){}"><span class=moon aria-hidden=true>🌙</span><span class=sun aria-hidden=true>☀️</span></button>)HTML")+(gear?"<a href=/ aria-label=Settings title=Settings>⚙️</a>":"")+"</div></header>"+body);
}
void redirect(const char* path) { web.sendHeader("Location",path); web.send(303,"text/plain",""); }
bool authorized(bool post=false) {
  if(session.length() && millis()-lastUse < 1800000UL && web.header("Cookie") == "sid="+session && (!post || web.arg("csrf")==session)) {
    lastUse=millis(); return true;
  }
  redirect("/login"); return false;
}
String form(const char* action) {
  return String("<form method=post action=\"")+action+"\"><input type=hidden name=csrf value="+session+">";
}
void loginPage(const char* message="") {
  page(String("<section><h2>Sign in</h2><p>")+message+"</p><p>Account: admin</p><form method=post action=/login><label>Dashboard password<input type=password name=password required autocomplete=current-password></label><button>Sign in</button></form></section>");
}
String layout(const String& content, bool led=false, bool ocr=false, bool editor=false, bool voice=false) {
  String s=R"HTML(<div class=layout><nav id=sidebar aria-label=Functions><button type=button id=menu aria-label="Toggle sidebar labels" aria-controls=tabs aria-expanded=true><span aria-hidden=true>☰</span><span class=tab-label>Workspace</span></button><div id=tabs>)HTML";
  s+=String("<a href=/matrix aria-label=\"LED Matrix\" title=\"LED Matrix\"")+(led?" aria-current=page":"")+"><span class=nav-icon aria-hidden=true>▦</span><span class=tab-label>LED Matrix</span></a>";
  s+=String("<a href=/image-ocr aria-label=\"Image to Text (OCR)\" title=\"Image to Text (OCR)\"")+(ocr?" aria-current=page":"")+"><span class=nav-icon aria-hidden=true>▤</span><span class=tab-label>Image to Text (OCR)</span></a>";
  s+=String("<a href=/text-editor aria-label=\"Text Editor\" title=\"Text Editor\"")+(editor?" aria-current=page":"")+"><span class=nav-icon aria-hidden=true>✎</span><span class=tab-label>Text Editor</span></a>";
  s+=String("<a href=/voice-commands aria-label=\"Voice Commands\" title=\"Voice Commands\"")+(voice?" aria-current=page":"")+"><span class=nav-icon aria-hidden=true>🎙</span><span class=tab-label>Voice Commands</span></a>";
  return s+"</div></nav><main>"+content+R"HTML(</main></div><script>
const rail=document.getElementById('sidebar'), menu=document.getElementById('menu');
function compact(on){rail.classList.toggle('compact',on);menu.setAttribute('aria-expanded',!on)}
try{const saved=localStorage.getItem('sidebar');compact(saved===null?innerWidth<540:saved==='closed')}catch(e){}
document.addEventListener('keydown',e=>{if(e.key==='Escape'&&!rail.classList.contains('compact')){menu.click();menu.focus()}});
menu.onclick=()=>{rail.classList.add('user-toggled');const on=!rail.classList.contains('compact');compact(on);try{localStorage.setItem('sidebar',on?'closed':'open')}catch(e){}};
</script>)HTML";
}
String documentColumns;
bool documentMode=false;
unsigned docBrightness=10, docSpeed=40;
uint32_t docColor=0x0080ff;
unsigned frame=0;
uint32_t frameAt=0;
uint32_t scaled(uint32_t c,unsigned n){return matrix.Color((c>>16)*n/100,((c>>8)&255)*n/100,(c&255)*n/100);}
bool startupBattery=true;
constexpr uint8_t startupMaxBrightness=10;
uint8_t startupBrightness=1;
constexpr unsigned batteryFrames=17;
unsigned batteryDelay(unsigned f){return f==0?250:f<=9?270:f%2?230:200;}
uint32_t batteryPixel(unsigned x,unsigned y,unsigned f){
  if(((y==0 || y==7) && x>=1 && x<=27) ||
     (y>=1 && y<=6 && (x==0 || x==28)) ||
     (y>=2 && y<=5 && (x==29 || x==30))) return 0xffffff;
  if(y<1 || y>6 || x<2 || x>27 || (x-2)%3==2) return 0;
  if(f<=9) return (x-2)/3<f?0xff0000:0;
  return f%2?0x00ff00:0;
}
void playStartupBattery(){
  for(unsigned f=0;f<batteryFrames;f++){
    for(unsigned y=0;y<8;y++) for(unsigned x=0;x<32;x++)
      panel.setPixelColor(pixelIndex(x,y),scaled(batteryPixel(x,y,f),bootSplashLevel));
    panel.show();
    delay(batteryDelay(f));
  }
}
String batteryPreview(){
  String s=R"HTML(<button type=button id=playBoot>Play battery simulation</button><canvas id=bootCanvas hidden width=32 height=8 aria-label="Battery animation preview" style="width:100%;max-width:384px;image-rendering:pixelated;background:#101318"></canvas><small>Browser only. Colors are boosted for visibility.</small><script>(()=>{const frames=[)HTML";
  for(unsigned f=0;f<batteryFrames;f++){
    if(f) s+=',';
    s+='['; s+=batteryDelay(f); s+=",'";
    for(unsigned y=0;y<8;y++) for(unsigned x=0;x<32;x++){
      const auto c=batteryPixel(x,y,f);
      s+=c==0xffffff?'w':c==0xff0000?'r':c==0x00ff00?'g':'.';
    }
    s+="']";
  }
  s+=R"HTML(];const b=document.getElementById('playBoot'),c=document.getElementById('bootCanvas'),ctx=c.getContext('2d');
  b.onclick=async()=>{b.disabled=true;c.hidden=false;
    for(const [ms,pixels] of frames){
      for(let i=0;i<pixels.length;i++){
        ctx.fillStyle=({w:'#ddd',r:'#ff3045',g:'#25ff60'})[pixels[i]]||'#101318';
        ctx.fillRect(i%32,Math.floor(i/32),1,1);
      }
      await new Promise(resolve=>setTimeout(resolve,ms));
    }
    ctx.clearRect(0,0,32,8);b.disabled=false;
  };})();</script>)HTML";
  return s;
}
void paintDocument(){
  const unsigned cycle=documentColumns.length()+32;
  const uint32_t color=scaled(docColor,docBrightness);
  bool changed=false;
  for(unsigned x=0;x<32;x++){
    unsigned col=(frame+x)%cycle;
    uint8_t bits=col<32?0:uint8_t(documentColumns[col-32]);
    for(unsigned y=0;y<8;y++){
      unsigned i=pixelIndex(x,y);
      uint32_t next=(bits&(1<<y))?color:0;
      if(matrix.getPixelColor(i)!=next){matrix.setPixelColor(i,next);changed=true;}
    }
  }
  if(changed)showScene();
}
String controls(const char* prefix,uint32_t rgb,unsigned level){
  char c[8];snprintf(c,sizeof c,"#%06lx",(unsigned long)rgb);
  String id=prefix;
  return "<label>Color palette<select id="+id+"Palette><option value=\"\">Custom color</option><option value=#ff0000>Red</option><option value=#ff8000>Orange</option><option value=#ffff00>Yellow</option><option value=#00ff00>Green</option><option value=#00ffff>Cyan</option><option value=#0080ff>Blue</option><option value=#8000ff>Purple</option><option value=#ff00ff>Pink</option><option value=#ffffff>White</option><option value=#000000>Black</option></select></label><label>Custom color<input type=color name=color id="+id+"Color value="+c+"></label><label>Brightness <output id="+id+"Percent></output><input type=range name=brightness min=0 max=100 id="+id+"Level value="+level+"></label>";
}
void matrixPage() {
  if(!authorized())return;
  String s=R"HTML(<section><div class=matrix-heading><h2>LED Matrix</h2><span>Document Read</span></div>
<button type=button id=previewToggle aria-controls=preview aria-expanded=false>Show simulation</button>
<figure id=preview hidden><div id=pixels role=img aria-label="Simulated 8 by 32 LED matrix"></div><figcaption>Brightness shows LED output level, not perceived brightness. Document Read updates live.</figcaption></figure>
<small>Full white at 100% may draw up to about 15.4 A. Use a separate 5 V supply and wiring rated for the load before raising brightness.</small>
<div id=docControls>)HTML";
  s+=form("/document")+controls("doc",docColor,docBrightness);
  s+=String("<label>Scroll speed <output id=speedValue></output><input type=range id=speed name=speed min=1 max=100 value=")+docSpeed+"></label>";
  s+=R"HTML(<p>Send text from the <a href=/text-editor>Text Editor</a> to display it here.</p><small id=liveStatus role=status></small></form></div>
<script>
(()=>{
const by=id=>document.getElementById(id), preview=by('preview'), pixels=by('pixels');
let cols=[])HTML";
  s+=", saved='";
  const char* hex="0123456789abcdef";
  for(unsigned i=0;i<documentColumns.length();i++){uint8_t v=documentColumns[i];s+=hex[v>>4];s+=hex[v&15];}
  s+="';";
  s+=R"HTML(
function decode(h){return (h.match(/../g)||[]).map(v=>parseInt(v,16))}
cols=decode(saved);let frame=0,last=0;
for(let i=0;i<256;i++)pixels.appendChild(document.createElement('i'));
function render(){
  const level=+by('docLevel').value, rgb=parseInt(by('docColor').value.slice(1),16);
  by('docPercent').textContent=by('docLevel').value+'%';
  by('speedValue').textContent=by('speed').value+'%';
  if(preview.hidden)return;
  // Match the firmware's integer PWM values, then encode linear light for sRGB.
  const pwm=[rgb>>16,(rgb>>8)&255,rgb&255].map(v=>Math.floor(v*level/100));
  const color='rgb('+pwm.map(v=>{
    const linear=v/255;
    return Math.round(255*(linear<=0.0031308?12.92*linear:1.055*Math.pow(linear,1/2.4)-0.055));
  }).join(',')+')';
  for(let i=0;i<256;i++){
    const col=(frame+i%32)%(cols.length+32);
    const on=col>=32&&(cols[col-32]&(1<<(i>>5)));
    pixels.children[i].style.background=on&&level&&rgb?color:'';
  }
}
function tick(now){
  if(!preview.hidden&&now-last>=310-3*Number(by('speed').value)){
    last=now;frame=(frame+1)%(cols.length+32);render();
  }
  requestAnimationFrame(tick);
}
const toggle=by('previewToggle');
function showPreview(show){preview.hidden=!show;toggle.textContent=show?'Hide simulation':'Show simulation';toggle.setAttribute('aria-expanded',show);render()}
try{showPreview(localStorage.getItem('matrixPreview')==='shown')}catch(e){}
toggle.onclick=()=>{showPreview(preview.hidden);try{localStorage.setItem('matrixPreview',preview.hidden?'hidden':'shown')}catch(e){}};
const docForm=by('docControls').querySelector('form');
let liveTimer, livePending=false, liveBusy=false;
async function sendLive(){
  livePending=true;
  if(liveBusy)return;
  liveBusy=true;
  try{
    while(livePending){
      livePending=false;
      const body=new URLSearchParams(new FormData(docForm));
      body.set('live','1');
      const res=await fetch('/document',{method:'POST',body});
      if(res.status!==204)throw Error();
      by('liveStatus').textContent='';
    }
  }catch(e){by('liveStatus').textContent='Could not update the panel. Check your connection and try again.'}
  finally{liveBusy=false}
}
{
  const k='doc';
  const picker=by(k+'Color'), palette=by(k+'Palette');
  const sync=()=>{palette.value=picker.value;if(palette.selectedIndex<0)palette.value=''};
  sync();
  palette.onchange=()=>{
    if(!palette.value){if(picker.showPicker)picker.showPicker();else picker.focus();return}
    picker.value=palette.value;picker.dispatchEvent(new Event('input'));
  };
  picker.addEventListener('input',sync);
}
for(const id of ['docLevel','docColor','speed']){
  const update=()=>{
    if(!liveTimer)liveTimer=setTimeout(()=>{liveTimer=0;sendLive()},60);
    render();
  };
  by(id).oninput=update;by(id).onchange=update;
}
docForm.onsubmit=e=>e.preventDefault();
render();requestAnimationFrame(tick);
})();
</script></section>)HTML";
  page(layout(s,true),200,true);
}
#include "image_web.h"
#include "voice_model_upload.h"
#include "speech_model_init.h"
String terminalPanel();
void dashboard() {
  if(!authorized()) return;
  const String tab=web.arg("tab");
  const int active=tab=="login"?1:tab=="startup"?2:tab=="behavior"?3:0;
  const char* names[]={"WiFi","Login","Startup","Behavior"};
  const char* urls[]={"/","/?tab=login","/?tab=startup","/?tab=behavior"};
  String s="<h2>Settings</h2><div class=settings-tabs role=group aria-label=Settings>";
  for(int i=0;i<4;i++) s+=String("<a href='")+urls[i]+"'"+(i==active?" aria-current=page":"")+">"+names[i]+"</a>";
  s+="</div>";
  if(active==0){
  s+="<section><h2>Wi-Fi</h2><p>Router: ";
  if(WiFi.status()==WL_CONNECTED) s+=escape(WiFi.SSID())+" &middot; <strong>"+WiFi.localIP().toString()+"</strong>";
  else s+="Not connected. After saving, allow a few seconds and refresh.";
  s+="</p><p>Direct connection: "+escape(apName)+" &middot; <strong>"+WiFi.softAPIP().toString()+"</strong></p>";
  s+=form("/scan")+"<button>Scan nearby 2.4 GHz networks</button></form>";
  int n=WiFi.scanComplete();
  if(n==-1) s+="<p>Scan running. <a href=/>Refresh results</a></p>";
  else if(n==0) s+="<p>No networks found.</p>";
  s+=form("/join")+"<label>Wi-Fi network<select name=network id=network required ";
  if(n<=0) s+="disabled ";
  s+=R"HTML(onchange="const locked=this.value.startsWith('1'); const key=document.getElementById('routerKey'); key.disabled=!locked; key.required=locked; if(!locked) key.value=''; document.getElementById('routerPassword').hidden=!locked"><option value="" selected disabled>Select a scanned network</option>)HTML";
  for(int i=0;i<n && i<50;i++) {
    String name=escape(WiFi.SSID(i));
    if(!name.length()) continue;
    bool locked=WiFi.encryptionType(i)!=WIFI_AUTH_OPEN;
    s+=String("<option value=\"")+(locked?"1":"0")+name+"\">"+name+(locked?" (secured)":" (open)")+"</option>";
  }
  s+="</select></label><div id=routerPassword hidden><label>Router password<input id=routerKey type=password name=key maxlength=63 disabled></label></div><button";
  if(n<=0) s+=" disabled";
  s+=">Save and connect</button></form>";
  s+=form("/hotspot")+"<label>Hotspot name<input name=ssid maxlength=32 required value=\""+escape(apName)+"\"></label><label>New hotspot password<input type=password name=key minlength=8 maxlength=63 required></label><button>Save hotspot and restart</button></form></section>";
  }else if(active==1){
  s+="<section><h2>Login</h2><p>Signed in as admin.</p>"+form("/password")+"<label>New dashboard password<input type=password name=key minlength=12 maxlength=63 required></label><button>Change password and sign out</button></form>"+form("/logout")+"<button>Sign out</button></form></section>";
  }else if(active==2){
  s+="<section><h2>Matrix startup</h2>"+form("/startup-battery");
  s+=String(R"HTML(<label>Battery animation<select name=enabled onchange="const off=this.value==='0';document.getElementById('bootBrightnessBox').hidden=off;document.getElementById('bootBrightness').disabled=off"><option value=1)HTML")+(startupBattery?" selected":"")+">On</option><option value=0"+(!startupBattery?" selected":"")+">Off</option></select></label>";
  s+=String("<div id=bootBrightnessBox")+(startupBattery?"":" hidden")+"><label>Startup brightness <output id=bootPercent for=bootBrightness>"+startupBrightness+"%</output>";
  s+=String(R"HTML(<input type=range id=bootBrightness name=brightness min=1 oninput="document.getElementById('bootPercent').textContent=this.value+'%'" max=)HTML")+startupMaxBrightness+" value="+startupBrightness+(startupBattery?"":" disabled")+"></label></div><small>Applies the next time the ESP32 starts.</small><button>Save startup setting</button></form>";
  s+=batteryPreview()+"</section>";
  }else s+=terminalPanel();
  page(layout(s),200,true);
}
void ocrDashboard() {
  if(!authorized()) return;
  page(layout(imagePanel(),false,true),200,true);
}
String terminalPanel(){
  String s=R"HTML(<section id=picoTerminal><h3>Luckfox serial terminal</h3>
<p>Send a command the Mini B listener understands, such as <code>ping</code> or <code>ocr</code>. Start its serial script first. Recent UART output (last 4 KB):</p>
<pre id=picoOutput tabindex=0 aria-label="UART output" style="height:max(12rem, 60vh);overflow:auto;white-space:pre-wrap;overflow-wrap:anywhere;background:var(--bg);padding:.5rem"></pre>)HTML";
  s+=form("/pico-command")+R"HTML(<button type=button id=picoPing>ping</button><br><label for=picoCmd>Command (63 bytes max)</label><div style="display:flex;gap:.5rem;align-items:center"><input id=picoCmd type=text name=cmd maxlength=63 required autocomplete=off spellcheck=false style="flex:1;min-width:0"><button type=submit>Send</button></div></form>
<p id=picoStatus role=status></p></section>
<script>(()=>{
const panel=document.getElementById('picoTerminal'), output=document.getElementById('picoOutput'), status=document.getElementById('picoStatus'), form=panel.querySelector('form'), button=form.querySelector('[type=submit]'), ping=document.getElementById('picoPing');
let reading=false;
async function poll(){
  if(document.hidden||reading)return;
  reading=true;
  try{
    const r=await fetch('/pico-output',{cache:'no-store',redirect:'error'});
    if(!r.ok)throw Error();
    const text=await r.text();
    if(text!==output.textContent){
      const follow=output.scrollHeight-output.scrollTop-output.clientHeight<24;
      output.textContent=text;
      if(follow)output.scrollTop=output.scrollHeight;
    }
  }catch(e){status.textContent='Could not read UART output. Check your connection and sign-in.';}
  finally{reading=false;}
}
poll();
setInterval(poll,1200);
async function send(body){
  if(button.disabled)return;
  button.disabled=ping.disabled=true;
  try{
    const r=await fetch(form.action,{method:'POST',body,redirect:'error'});
    status.textContent=r.ok?'Command sent. Watch the UART output.':await r.text();
    poll();
  }catch(e){status.textContent='Could not send. Check your connection and sign-in.';}
  finally{button.disabled=ping.disabled=false;}
}
form.onsubmit=e=>{e.preventDefault();send(new URLSearchParams(new FormData(form)));};
ping.onclick=()=>{const body=new URLSearchParams(new FormData(form));body.set('cmd','ping');send(body);};
})();</script>)HTML";
  return s;
}
// Save pixels (including zero columns) and their playback settings together.
constexpr char savedDocPath[]="/matrix-document";
constexpr char pendingDocPath[]="/matrix-document.tmp";
bool saveDocument(const String& columns, unsigned level, unsigned speed, uint32_t color){
  if(!imageOcr::mounted)return false;
  File f=LittleFS.open(pendingDocPath,"w");
  if(!f)return false;
  const uint8_t header[]={1,uint8_t(level),uint8_t(speed),uint8_t(color>>16),uint8_t(color>>8),uint8_t(color)};
  const bool written=f.write(header,sizeof(header))==sizeof(header) &&
    f.write(reinterpret_cast<const uint8_t*>(columns.c_str()),columns.length())==columns.length();
  f.close();
  if(written && LittleFS.rename(pendingDocPath,savedDocPath))return true;
  LittleFS.remove(pendingDocPath);
  return false;
}
void restoreDocument(){
  if(!imageOcr::mounted)return;
  File f=LittleFS.open(savedDocPath,"r");
  uint8_t header[6];
  if(!f || f.size()<=sizeof(header) || f.size()>sizeof(header)+6000 ||
     (f.size()-sizeof(header))%6 || f.read(header,sizeof(header))!=sizeof(header) ||
     header[0]!=1 || header[1]>100 || header[2]<1 || header[2]>100)return;
  const size_t count=f.size()-sizeof(header);
  String columns;
  if(!columns.reserve(count))return;
  for(size_t i=0;i<count;i++){
    const int value=f.read();
    if(value<0 || !columns.concat(char(value)))return;
  }
  documentColumns=std::move(columns);
  docBrightness=header[1];docSpeed=header[2];
  docColor=(uint32_t(header[3])<<16)|(uint32_t(header[4])<<8)|header[5];
}
unsigned long restartAt=0;
bool valid(const String& s, unsigned min, unsigned max) {
  if(s.length()<min || s.length()>max) return false;
  for(unsigned i=0;i<s.length();i++) if((uint8_t)s[i]<32 || s[i]==127) return false;
  return true;
}
void bad() { page("<p>Invalid name or password length. <a href=/>Go back</a></p>",400); }
void logout() {
  session="";
  web.sendHeader("Set-Cookie","sid=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict"); redirect("/login");
}
// Keep the setup network up independently of the router connection.
static void maintainDashboardNetwork() {
  static uint32_t lastCheck;
  static bool checked=false;
  const uint32_t now=millis();
  if(checked && now-lastCheck<5000) return;
  checked=true;
  lastCheck=now;
  if(!(WiFi.getMode() & WIFI_AP) || WiFi.softAPIP()==IPAddress()) {
    if(WiFi.softAP(apName.c_str(),apKey.c_str())) {
      Serial.println("Hotspot: "+apName+" at http://"+WiFi.softAPIP().toString());
    } else {
      Serial.println("Hotspot could not start; retrying in 5 seconds.");
    }
  }
}

static std::atomic<bool> nameRefresh{true};
static void maintainDashboardName() {
  static bool ready=false;
  static uint32_t attemptedAt;
  static IPAddress advertisedAP;
  const IPAddress ap=WiFi.softAPIP();
  const uint32_t now=millis();
  const bool changed=nameRefresh.exchange(false) || ap!=advertisedAP;
  if(!changed && (ready || now-attemptedAt<1000)) return;
  attemptedAt=now;
  advertisedAP=ap;
  if(ready) MDNS.end();
  ready=MDNS.begin("gsmart");
  if(ready) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("Dashboard name: http://gsmart.local");
  }
}

void voicePage(){
  if(!authorized())return;
  const bool mic=web.arg("tab")=="microphone", test=web.arg("tab")=="test";
  String content=String("<h2>Voice Commands</h2><div class=settings-tabs role=group aria-label=\"Voice settings\"><a href=/voice-commands")+(web.arg("tab").isEmpty()?" aria-current=page":"")+">Push-to-Talk</a><a href=/voice-commands?tab=microphone"+(mic?" aria-current=page":"")+">Microphone Settings</a><a href=/voice-commands?tab=test"+(test?" aria-current=page":"")+">Voice Command Test</a></div>";
  if(!audioSamples)content+="<p role=alert>Microphone capture is unavailable: could not allocate the audio buffer in PSRAM.</p>";
  else if(!audioTask)content+="<p role=alert>Microphone capture is unavailable: the audio task could not start.</p>";
  if(web.arg("tab")=="model"){page(layout(content+voiceModel::panel(),false,false,false,true),200,true);return;}
  content+="<p><a href=/voice-commands?tab=model>Voice Model Upload</a></p>";
  if(test){
    content+=String("<section><h3>Voice Command Test</h3><p>Use the physical push-to-talk button and say a configured phrase. ")+
      (singlePress.load()?"Press once and wait about three seconds.":"Press again to finish recording.")+
      " Recognized commands still control the matrix as usual.</p><p>Model status: "+speech::status+
      "</p>"+(pttEnabled.load()?"":"<p>Push-to-talk is off or unavailable.</p>");
    content+=R"HTML(<p id=voiceProgress role=status>Checking recognition status…</p>
<p id=voiceLatest aria-live=polite></p>
<p>Confidence is MultiNet's score for the matched phrase, not a measured accuracy rate. This test does not transcribe other speech.</p></section>
<script>(()=>{
  const progress=document.getElementById('voiceProgress'), latest=document.getElementById('voiceLatest');
  let shown;
  async function poll(){
    try{
      const response=await fetch('/voice-test-status',{cache:'no-store',signal:AbortSignal.timeout(2500)});
      if(!response.ok || response.redirected)throw Error();
      const r=await response.json();
      const status=r.listening?'Listening…':r.processing?'Processing…':'Waiting for push-to-talk';
      if(progress.textContent!==status)progress.textContent=status;
      if(shown!==r.sequence){
        shown=r.sequence;
        latest.textContent=!r.sequence?'No attempts since restart.':
          `Attempt ${r.sequence}: `+(!r.ready?'Recognition unavailable.':!r.samples?'No audio captured.':
          !r.command?'No command matched.':`Matched “${r.phrase}” → ${r.command}. Confidence: ${r.confidence===null?'unavailable':r.confidence+'%'}.`);
      }
    }catch(e){progress.textContent='Cannot read test status. Check the connection or sign in again.';}
    setTimeout(poll,500);
  }
  poll();
})();</script>)HTML";
    page(layout(content,false,false,false,true),200,true);return;
  }
  if(mic){
    content+="<section><h3>Microphone Settings</h3><p>Start the test and speak near the connected microphone. Only the input level is sent to this page. The physical push-to-talk button takes priority.</p>";
    content+=form("/mic-test");
    content+=R"HTML(<button id=micToggle type=button>Test Mic</button>
    <p><meter id=micMeter min=0 max=4095 value=0 aria-label="Microphone input level"></meter> <output id=micValue>—</output></p>
    <p id=micStatus role=status>Test off.</p></form></section>
    <script>(()=>{
      const button=document.querySelector('#micToggle'), meter=document.querySelector('#micMeter'),
        value=document.querySelector('#micValue'), status=document.querySelector('#micStatus');
      const csrf=button.form.elements.csrf.value;
      let active=false, generation=0;
      async function request(on){
        const r=await fetch('/mic-test',{method:'POST',redirect:'error',cache:'no-store',
          body:new URLSearchParams({csrf,on:on?'1':'0'}),signal:AbortSignal.timeout(2000)});
        if(!r.ok)throw Error();
        return r.json();
      }
      function reset(message){active=false;++generation;button.textContent='Test Mic';meter.value=0;value.textContent='—';status.textContent=message;}
      async function poll(id){
        try{
          const data=await request(true);
          if(id!==generation)return;
          meter.value=data.level;value.textContent=data.busy?'—':data.level+' / 4095';
          status.textContent=data.busy?'Paused while push-to-talk is listening.':'Testing — speak near the microphone.';
          setTimeout(()=>{if(id===generation)poll(id)},150);
        }catch{if(id===generation)reset('Microphone test unavailable. Check the dashboard connection and try again.');}
      }
      button.onclick=async()=>{
        if(active){reset('Test off.');button.disabled=true;try{await request(false)}catch{}finally{button.disabled=false;}return;}
        active=true;button.textContent='Stop Mic Test';status.textContent='Starting test…';poll(++generation);
      };
      addEventListener('pagehide',()=>{if(active){++generation;navigator.sendBeacon('/mic-test',new URLSearchParams({csrf,on:'0'}));}});
    })();</script>)HTML";
    page(layout(content,false,false,false,true),200,true);return;
  }
  content+="<section><p>Choose how the physical push-to-talk button works. In Two presses mode, press once to start listening and again to process the command. In Single press mode, press once, say your command, and wait about three seconds for it to process automatically. Audio is held briefly in memory on the ESP32 and is not sent to the browser.</p><p>Offline recognition runs after you stop listening.</p>";
  if(web.arg("saved")=="1")content+="<p role=status>Voice settings saved.</p>";
  content+=String("<p role=status>")+speech::status+"</p>";
  if(speech::lock){
    content+=form("/voice-phrases");
    for(int i=0;i<5;++i)content+=String("<label>")+speech::defaults[i]+"<input required maxlength=48 name=p"+i+" value=\""+speech::phrases[i]+"\"></label>";
    content+="<button>Save spoken phrases</button></form>";
  }
  content+=form("/voice-commands");
  content+=String("<label><input type=checkbox name=enabled value=1")+(voiceEnabled?" checked":"")+"> Enable push-to-talk</label>";
  content+=String("<label><input type=checkbox name=orb value=1")+(voiceOrb?" checked":"")+"> Show spinning rainbow orb while listening</label>";
  content+=String("<label>Push-to-talk mode <select name=pttMode><option value=toggle")+
    (singlePress.load()?"":" selected")+">Two presses</option><option value=single"+
    (singlePress.load()?" selected":"")+">Single press (automatic after 3 seconds)</option></select></label>";
  content+="<button>Save voice settings</button></form></section>";
  page(layout(content,false,false,false,true),200,true);
}

void setup() {
  Serial.begin(115200);
  Serial.println(voiceModel::target() ? "Voice model upload: model slot ready" : "Voice model upload: model slot missing or incompatible");
  Serial2.setRxBufferSize(4096);
  Serial2.begin(picoLink::uartBaud, SERIAL_8N1, picoLink::uartRx, picoLink::uartTx);
  printPicoInfo();
  store.begin("dashboard");
  const uint8_t voiceSettings=store.getUChar("voiceSettings",3);
  voiceEnabled=voiceSettings&1;
  voiceOrb=voiceSettings&2;
  singlePress.store(voiceSettings&4);
  startupBattery=store.getBool("bootBattery",true);
  startupBrightness=constrain(store.getUChar("bootBright",1),1,startupMaxBrightness);
  setupImageWeb();
  restoreDocument();
  panel.begin();
  panel.clear();
  panel.show();
  pinMode(PTT_PIN,INPUT_PULLUP);
  analogReadResolution(12);
  // Initialize the ADC channel before setting its per-pin attenuation.
  (void)analogRead(MIC_PIN);
  analogSetPinAttenuation(MIC_PIN,ADC_11db);
  audioSamples=static_cast<uint16_t*>(heap_caps_malloc(AudioCapacity*sizeof(*audioSamples),MALLOC_CAP_SPIRAM));
  if(!audioSamples)Serial.println("PTT: PSRAM audio buffer unavailable");
  else if(xTaskCreatePinnedToCore(captureSpeech,"ptt",16384,nullptr,1,&audioTask,0)!=pdPASS)
    Serial.println("PTT: audio task unavailable");
  admin=store.getString("admin","CHANGE-ME-DASHBOARD");
  // One-time dashboard recovery. Do not touch Wi-Fi or document storage.
  if(!store.getBool("adminResetV2",false) || !admin.length()) {
    const String replacement="CHANGE-ME-DASHBOARD";
    if(store.putString("admin",replacement)==replacement.length()) {
      admin=replacement;
      Serial.println("Dashboard password reset applied.");
      if(!store.putBool("adminResetV2",true))
        Serial.println("Dashboard reset marker could not be saved; reset will retry on next boot.");
    } else {
      Serial.println("Dashboard password reset failed: could not save password.");
    }
  }
  apName=store.getString("apName","ESP32-Setup");
  apKey=store.getString("apKey","CHANGE-ME-HOTSPOT");
  // Apply the requested hotspot password once, including on existing installs.
  if(!store.getBool("apDefaultV1",false) || !apKey.length()) {
    apKey="CHANGE-ME-HOTSPOT";
    if(store.putString("apKey",apKey)==apKey.length()) store.putBool("apDefaultV1",true);
  }
  WiFi.persistent(false);
  // Reannounce on router joins, including reconnects with the same IP.
  WiFi.onEvent([](WiFiEvent_t event) {
    if(event==ARDUINO_EVENT_WIFI_STA_GOT_IP ||
       event==ARDUINO_EVENT_WIFI_STA_DISCONNECTED) nameRefresh.store(true);
  });
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(true);
  // Start the AP explicitly even if the interface already has an IP.
  if(WiFi.softAP(apName.c_str(),apKey.c_str())) {
    Serial.println("Hotspot: "+apName+" at http://"+WiFi.softAPIP().toString());
  } else {
    Serial.println("Hotspot failed to start.");
  }
  maintainDashboardNetwork();
  String ssid=store.getString("ssid","");
  if(ssid.length()) WiFi.begin(ssid.c_str(),store.getString("wifiKey","").c_str());
  else if(strcmp(defaultWifiSsid,"YOUR_WIFI_SSID")!=0) WiFi.begin(defaultWifiSsid,defaultWifiPassword);
  const char* headers[]={"Cookie","X-OCR-Token"}; web.collectHeaders(headers,2);
  web.on("/image-ocr",HTTP_GET,ocrDashboard);
  voiceModel::routes();
  web.on("/voice-commands",HTTP_GET,voicePage);
  web.on("/voice-test-status",HTTP_GET,[]{
    if(!authorized())return;
    VoiceAttempt attempt;
    portENTER_CRITICAL(&voiceAttemptMux);
    attempt=voiceAttempt;
    portEXIT_CRITICAL(&voiceAttemptMux);
    const bool match=attempt.command>=1 && attempt.command<=5;
    const float score=attempt.confidence;
    // Registered phrases are restricted to letters and spaces.
    String json=String("{\"sequence\":")+attempt.sequence+",\"samples\":"+attempt.samples+
      ",\"ready\":"+(attempt.ready?"true":"false")+",\"listening\":"+(listeningState.load()?"true":"false")+
      ",\"processing\":"+(speechProcessing.load()?"true":"false")+",\"command\":";
    if(match)json+=String("\"")+speech::defaults[attempt.command-1]+"\"";
    else json+="null";
    json+=String(",\"phrase\":\"")+attempt.phrase+"\",\"confidence\":";
    json+=(match && score>=0 && score<=1)?String(score*100,1):String("null");
    json+='}';
    web.sendHeader("Cache-Control","no-store");
    web.send(200,"application/json",json);
  });
  web.on("/mic-test",HTTP_POST,[]{
    if(!authorized(true))return;
    if(!audioTask){web.send(503,"application/json","{}");return;}
    const bool on=web.arg("on")=="1", busy=captureAudio.load();
    if(on){
      const uint32_t now=millis(), previous=micTestUntil.exchange((now+2500)|1U);
      if(!previous || int32_t(previous-now)<=0)micLevel.store(0);
      if(!busy)xTaskNotifyGive(audioTask);
    }else{micTestUntil.store(0);micLevel.store(0);}
    web.sendHeader("Cache-Control","no-store");
    web.send(200,"application/json",String("{\"level\":")+(on&&!busy?micLevel.load():0)+",\"busy\":"+(busy?"true":"false")+"}");
  });
  web.on("/voice-phrases",HTTP_POST,[]{
    if(!authorized(true))return;
    if(!speech::lock || captureAudio.load() || xSemaphoreTake(speech::lock,0)!=pdTRUE){web.send(409,"text/plain","Recognition unavailable or busy.");return;}
    String next[5],old[5],packed;
    bool ok=true;
    for(int i=0;i<5;++i){
      next[i]=web.arg(String("p")+i); next[i].trim();next[i].toLowerCase();
      if(!next[i].length() || next[i].length()>48)ok=false;
      for(char c:next[i])if(c!=' ' && (c<'a' || c>'z'))ok=false;
      for(int j=0;j<i;++j)if(next[i]==next[j])ok=false;
      old[i]=speech::phrases[i];packed+=next[i]+"|";
    }
    if(ok){
      for(int i=0;i<5;++i)speech::phrases[i]=next[i];
      if(!(ok=speech::configure() && store.putString("srPhrases",packed)>0)){
        for(int i=0;i<5;++i)speech::phrases[i]=old[i];
        speech::configure();
      }
    }
    xSemaphoreGive(speech::lock);
    if(!ok){web.send(400,"text/plain","Phrases not saved. Use distinct English phrases with letters and spaces.");return;}
    redirect("/voice-commands?saved=1");
  });
  web.on("/voice-commands",HTTP_POST,[]{
    if(!authorized(true))return;
    const bool enabled=web.arg("enabled")=="1", orb=web.arg("orb")=="1";
    const bool single=web.arg("pttMode")=="single";
    const uint8_t flags=(enabled?1:0)|(orb?2:0)|(single?4:0);
    if((enabled!=voiceEnabled || orb!=voiceOrb || single!=singlePress.load()) && !store.putUChar("voiceSettings",flags)){
      web.send(500,"text/plain","Could not save voice settings.");return;
    }
    voiceEnabled=enabled;
    voiceOrb=orb;
    singlePress.store(single);
    pttEnabled.store(enabled && audioTask);
    orbEnabled.store(orb);
    redirect("/voice-commands?saved=1");
  });
  web.on("/text-editor",HTTP_GET,[]{if(authorized())page(layout(imagePanel(true),false,false,true),200,true);});
  web.on("/",HTTP_GET,dashboard);
  web.on("/pico-output",HTTP_GET,[]{
    if(!authorized())return;
    String output;
    if(!output.reserve(picoLogSize)){web.send(503,"text/plain","Output unavailable");return;}
    size_t start=(picoLogNext+sizeof(picoLog)-picoLogSize)%sizeof(picoLog);
    for(size_t i=0;i<picoLogSize;++i) output+=picoLog[(start+i)%sizeof(picoLog)];
    web.sendHeader("Cache-Control","no-store");
    web.send(200,"text/plain; charset=utf-8",output);
  });
  web.on("/pico-command",HTTP_POST,[]{
    if(!authorized(true))return;
    String cmd=web.arg("cmd");
    cmd.trim();
    if(!cmd.length() || cmd.length()>63){web.send(400,"text/plain","Enter a command of 1 to 63 bytes.");return;}
    for(size_t i=0;i<cmd.length();++i){
      const uint8_t c=cmd[i];
      if(c<32 || c==127){web.send(400,"text/plain","Enter one command without control characters.");return;}
    }
    const char* error=sendPicoCommand(cmd.c_str(),cmd.length());
    if(error)web.send(409,"text/plain",error);else web.send(204);
  });
  web.on("/startup-battery",HTTP_POST,[]{
    if(!authorized(true))return;
    const String value=web.arg("enabled");
    if(value!="0" && value!="1"){web.send(400,"text/plain","Invalid startup setting");return;}
    const bool enabled=value=="1";
    if(enabled){
      const String level=web.arg("brightness");
      const long brightness=level.toInt();
      if(brightness<1 || brightness>startupMaxBrightness || level!=String(brightness)){
        web.send(400,"text/plain","Invalid startup brightness");return;
      }
      if(brightness!=startupBrightness){
        if(!store.putUChar("bootBright",brightness)){
          web.send(500,"text/plain","Could not save startup brightness");return;
        }
        startupBrightness=brightness;
      }
    }
    if(enabled!=startupBattery && !store.putBool("bootBattery",enabled)){
      web.send(500,"text/plain","Could not save startup setting");return;
    }
    startupBattery=enabled;
    redirect("/?tab=startup");
  });
  web.on("/matrix",HTTP_GET,matrixPage);
  web.on("/document",HTTP_POST,[]{
    if(!authorized(true))return;
    String b=web.arg("brightness"), z=web.arg("speed"), c=web.arg("color"), h=web.arg("columns");
    if(web.arg("editor")=="1"){
      if(!h.length()){web.send(400,"text/plain","No text to display");return;}
      b=String(docBrightness);z=String(docSpeed);char color[8];snprintf(color,sizeof(color),"#%06lx",(unsigned long)docColor);c=color;
    }
    unsigned level=b.toInt(), speed=z.toInt();
    bool ok=b==String(level)&&level<=100&&z==String(speed)&&speed>=1&&speed<=100&&c.length()==7&&c[0]=='#'&&h.length()<=12000&&h.length()%12==0;
    for(unsigned i=1;i<c.length()&&ok;i++)ok=isxdigit((unsigned char)c[i]);
    for(unsigned i=0;i<h.length()&&ok;i++)ok=isxdigit((unsigned char)h[i]);
    if(web.arg("live")=="1"){
      if(!ok||h.length()){web.send(400,"text/plain","Invalid settings");return;}
      docBrightness=level;docSpeed=speed;docColor=strtoul(c.c_str()+1,nullptr,16);
      if(documentMode)paintDocument();
      web.send(204);return;
    }
    if(!ok||(!h.length()&&!documentColumns.length())){web.send(400,"text/plain","Choose a valid text file and settings, then try again.");return;}
    String next;
    if(h.length()){
      if(!next.reserve(h.length()/2)){web.send(503,"text/plain","Not enough memory for this document");return;}
      for(unsigned i=0;i<h.length();i+=2){char pair[]={h[i],h[i+1],0};next+=(char)strtoul(pair,nullptr,16);}
    }
    if(!saveDocument(h.length()?next:documentColumns,level,speed,strtoul(c.c_str()+1,nullptr,16))){
      web.send(500,"text/plain","Could not save the document to ESP32 storage");return;
    }
    if(h.length())documentColumns=std::move(next);
    docBrightness=level;docSpeed=speed;docColor=strtoul(c.c_str()+1,nullptr,16);
    documentMode=true;frame=0;frameAt=millis();paintDocument();if(web.arg("async")=="1")web.send(204);else redirect("/matrix");
  });
  web.on("/login",HTTP_GET,[]{loginPage();});
  web.on("/login",HTTP_POST,[]{
    unsigned long now=millis();
    if(lastAttempt && now-lastAttempt<1500) { loginPage("Wait a moment before trying again."); return; }
    lastAttempt=now;
    if(web.arg("password")!=admin) { loginPage("Incorrect password."); return; }
    session=makeToken(24); lastUse=now;
    web.sendHeader("Set-Cookie","sid="+session+"; Path=/; HttpOnly; SameSite=Strict"); redirect("/matrix");
  });
  web.on("/scan",HTTP_POST,[]{if(!authorized(true))return; if(WiFi.scanComplete()!=-1){WiFi.scanDelete(); WiFi.scanNetworks(true);}redirect("/");});
  web.on("/join",HTTP_POST,[]{
    if(!authorized(true))return;
    String choice=web.arg("network"), s=choice.substring(1), k=web.arg("key");
    int n=WiFi.scanComplete();
    bool found=false, locked=choice.startsWith("1");
    for(int i=0;i<n && i<50;i++) {
      bool secured=WiFi.encryptionType(i)!=WIFI_AUTH_OPEN;
      if(choice==(secured?"1":"0")+WiFi.SSID(i)) {found=true;break;}
    }
    if(!found) {page("<p>Select a network from the current scan results. <a href=/>Go back</a></p>",400);return;}
    if(!locked) k="";
    if(!valid(s,1,32)||(locked&&!valid(k,8,63))) {bad();return;}
    store.putString("ssid",s); store.putString("wifiKey",k);
    page("<p>Saved. If the hotspot drops briefly, reconnect and <a href=/>check the router IP</a>.</p>");
    WiFi.disconnect(); WiFi.begin(s.c_str(),k.c_str());
  });
  web.on("/hotspot",HTTP_POST,[]{
    if(!authorized(true))return;
    String s=web.arg("ssid"), k=web.arg("key");
    if(!valid(s,1,32)||!valid(k,8,63)){bad();return;}
    store.putString("apName",s); store.putString("apKey",k);
    page("<p>Saved. Reconnect to the renamed hotspot using its new password, then reopen the dashboard.</p>"); restartAt=millis()+1200;
  });
  web.on("/password",HTTP_POST,[]{if(!authorized(true))return; String k=web.arg("key"); if(!valid(k,12,63)){bad();return;} store.putString("admin",k); admin=k; logout();});
  web.on("/logout",HTTP_POST,[]{if(authorized(true))logout();});
  web.onNotFound([]{redirect("/");}); web.begin();
  documentMode=documentColumns.length()!=0;
  frame=0;frameAt=millis();
  matrix.clear();
  if(store.getUChar("speechBoot",0)==1){
    speech::status="Recognition skipped: the last start crashed. Upload a model and use Retry.";
  }else if(store.putUChar("speechBoot",1)!=1){
    speech::status="Recognition skipped: could not save the boot guard.";
  }else{
    speech::begin();
    if(store.putUChar("speechBoot",0)!=1)Serial.println("speech: could not clear boot guard");
  }
  pttEnabled.store(voiceEnabled && audioTask);
  orbEnabled.store(voiceOrb);
  bootSplashLevel=startupBattery?startupBrightness:0;
  sceneQueue=xQueueCreate(1,sizeof(SceneFrame));
  if(sceneQueue){
    showScene();
    splashRunning.store(bootSplashLevel!=0);
    if(xTaskCreatePinnedToCore(runPttDisplay,"ptt-display",4096,nullptr,2,nullptr,1)!=pdPASS){
      vQueueDelete(sceneQueue);
      sceneQueue=nullptr;
      splashRunning.store(false);
    }
  }
  printMemoryInfo();
}
static bool speechPaused=false;
void loop(){
  const int command=speech::result.exchange(0);
  if(command==1 && documentColumns.length()){documentMode=true;speechPaused=false;frame=0;frameAt=millis();paintDocument();}
  if(command==2)speechPaused=true;
  if(command==3){speechPaused=false;frameAt=millis();}
  if((command==4 || command==5) && documentMode){
    // Keep voice increases within the existing default brightness.
    if(command==4 && docBrightness<10)docBrightness=std::min(10u,docBrightness+2);
    if(command==5)docBrightness=docBrightness>2?docBrightness-2:0;
    paintDocument();
  }
  voiceModel::service();
  maintainDashboardNetwork();
  maintainDashboardName();
  imageOcr::service();
  servicePicoUart();
  web.handleClient();
  const bool active=listeningState.load();
  if(listening && !active)frameAt=millis();
  listening=active;
  if(!splashRunning.load() && !listening && !speechPaused && documentMode && millis()-frameAt>=310-3*docSpeed){
    frameAt=millis();frame=(frame+1)%(documentColumns.length()+32);paintDocument();
  }
  if(restartAt && int32_t(millis()-restartAt)>=0) ESP.restart();
  static IPAddress previous;
  IPAddress current=WiFi.status()==WL_CONNECTED?WiFi.localIP():IPAddress();
  if(current!=previous){previous=current; if(WiFi.status()==WL_CONNECTED) Serial.println("Router address: http://"+current.toString());}
  delay(2);
}
