#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "jmuxer_js.h"
#include "mkv_mux.h"

#define MAX_CLIENTS 16
#define HTTP_BUF_SIZE 2048
#define PIPE_BUF_BYTES 1048576
#define SOCK_SNDBUF_BYTES 1048576
#define NAL_BUF_SIZE (2 * 1024 * 1024)
#define MAX_PARAM_SIZE 1024
#define CLIENT_TX_BUF_SIZE (8 * 1024 * 1024)
#define CLIENT_DROP_THRESH (4 * 1024 * 1024)
#define LOW_LAT_DROP_THRESH (64 * 1024)
#define LOW_LAT_1080_DROP_THRESH (128 * 1024)
#define LOW_LAT_HIGH_BR_DROP_THRESH (256 * 1024)
#define LOW_LAT_NOTSENT_LOWAT 16384
#define FILE_SEND_CHUNK 65536

static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_stream_ready = 0;
static int g_stream_muted = 0;
static uint64_t g_mute_since_ms = 0;
static int g_reset_params = 0;

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void on_stream_ready(int sig) {
    (void)sig;
    g_stream_ready = 1;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* --- Minimal SHA-1 (RFC 3174) for WebSocket Handshake --- */
static inline uint32_t rol32(uint32_t v, int bits) {
    return (v << bits) | (v >> (32 - bits));
}

static void sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE,
             h3 = 0x10325476, h4 = 0xC3D2E1F0;
    size_t padded_len = ((len + 8) / 64 + 1) * 64;
    uint8_t *msg = calloc(padded_len, 1);
    if (!msg) return;
    memcpy(msg, data, len);
    msg[len] = 0x80;
    uint64_t bit_len = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) {
        msg[padded_len - 1 - i] = (uint8_t)(bit_len >> (i * 8));
    }

    for (size_t offset = 0; offset < padded_len; offset += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) {
            w[i] = ((uint32_t)msg[offset + i * 4] << 24) |
                   ((uint32_t)msg[offset + i * 4 + 1] << 16) |
                   ((uint32_t)msg[offset + i * 4 + 2] << 8) |
                   ((uint32_t)msg[offset + i * 4 + 3]);
        }
        for (int i = 16; i < 80; i++) {
            w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;            k = 0xCA62C1D6; }
            uint32_t temp = rol32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol32(b, 30); b = a; a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    free(msg);

    uint32_t h[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; i++) {
        out[i * 4]     = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(h[i]);
    }
}

/* --- Minimal Base64 --- */
static void base64_encode(const uint8_t *in, size_t len, char *out) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, j = 0;
    while (i < len) {
        size_t rem = len - i;
        uint32_t a = in[i++];
        uint32_t b = (rem > 1) ? in[i++] : 0;
        uint32_t c = (rem > 2) ? in[i++] : 0;
        uint32_t t = (a << 16) | (b << 8) | c;
        out[j++] = tbl[(t >> 18) & 63];
        out[j++] = tbl[(t >> 12) & 63];
        out[j++] = (rem > 1) ? tbl[(t >> 6) & 63] : '=';
        out[j++] = (rem > 2) ? tbl[t & 63]        : '=';
    }
    out[j] = '\0';
}

/* --- Embedded HTML Player (Loads /jmuxer.min.js locally) --- */
static const char INDEX_HTML_FMT[] =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<title>Pi Zero 2 W Stream</title>"
    "<style>"
    "body{margin:0;background:#000;color:#fff;font:14px/1.4 system-ui,sans-serif;"
    "display:flex;justify-content:center;align-items:center;height:100vh;overflow:hidden}"
    "video{max-width:100%%;max-height:100%%}"
    "#bar{position:fixed;top:12px;right:12px;display:flex;flex-wrap:wrap;justify-content:flex-end;gap:8px;z-index:10}"
    "button,select{background:rgba(20,20,20,.82);color:#fff;border:1px solid rgba(255,255,255,.22);"
    "border-radius:8px;padding:7px 11px;cursor:pointer;font:inherit;backdrop-filter:blur(6px)}"
    "button:hover,select:hover{background:rgba(45,45,45,.9)}"
    "button:disabled,select:disabled{opacity:.55;cursor:wait}"
    "select option{background:#181818;color:#fff}"
    "select optgroup{background:#121212;color:#aaa}"
    "#rec.on{background:#c62828;border-color:#ff6b6b}"
    "#preset.ll{background:#1565c0;border-color:#64b5f6}"
    "#hdmi.on{background:#2e7d32;border-color:#81c784}"
    "#mode.on{background:#00695c;border-color:#80cbc4}"
    "body.ui-hidden #bar,body.ui-hidden #menu{display:none!important}"
    "body.ui-hidden{cursor:none}"
    "#toast{position:fixed;bottom:18px;left:50%%;transform:translateX(-50%%);"
    "background:rgba(20,20,20,.88);color:#fff;border:1px solid rgba(255,255,255,.2);"
    "border-radius:8px;padding:7px 14px;font-size:13px;z-index:20;pointer-events:none;"
    "opacity:0;transition:opacity .25s;white-space:nowrap}"
    "#toast.show{opacity:1}"
    "#menu{position:fixed;top:54px;right:12px;width:320px;max-height:70vh;overflow:auto;"
    "background:rgba(18,18,18,.94);border:1px solid rgba(255,255,255,.18);border-radius:10px;"
    "padding:8px;display:none;z-index:10;backdrop-filter:blur(8px)}"
    "#menu.open{display:block}"
    ".row{display:flex;align-items:center;gap:8px;padding:6px 4px;"
    "border-bottom:1px solid rgba(255,255,255,.08)}"
    ".row:last-child{border-bottom:none}"
    ".name{flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;font-size:13px}"
    ".sz{color:#aaa;font-size:12px;white-space:nowrap}"
    "a.dl{color:#64b5f6;text-decoration:none;font-size:13px;white-space:nowrap}"
    "a.dl:hover{text-decoration:underline}"
    ".del{padding:2px 7px;font-size:12px;border-radius:6px;color:#ef9a9a}"
    ".empty{color:#888;padding:12px;text-align:center;font-size:13px}"
    ".hint{color:#888;font-size:11px;text-align:center;padding:6px 4px 2px;"
    "border-top:1px solid rgba(255,255,255,.08);margin-top:4px}"
    "</style>"
    "<script src='/jmuxer.min.js'></script>"
    "</head><body><video id='player' muted playsinline></video>"
    "<div id='bar'>"
    "<select id='preset' title='Quality &amp; Latency preset (Z toggles Smooth / LL)'>"
    "<optgroup label='720p'>"
    "<option value='balanced'>720p25 Smooth &middot; High</option>"
    "<option value='720p-base'>720p25 Smooth &middot; Base</option>"
    "<option value='720p-ll-high'>&#9889; 720p30 LL &middot; High</option>"
    "<option value='low-latency'>&#9889; 720p30 LL &middot; Base</option>"
    "</optgroup>"
    "<optgroup label='1080p25'>"
    "<option value='1080p'>1080p25 Smooth &middot; High</option>"
    "<option value='1080p-base'>1080p25 Smooth &middot; Base</option>"
    "<option value='1080p-ll-high'>&#9889; 1080p25 LL &middot; High</option>"
    "<option value='1080p-ll-base'>&#9889; 1080p25 LL &middot; Base</option>"
    "</optgroup>"
    "<optgroup label='1080p30'>"
    "<option value='1080p30'>1080p30 Smooth &middot; High</option>"
    "<option value='1080p30-base'>1080p30 Smooth &middot; Base</option>"
    "<option value='1080p30-ll-high'>&#9889; 1080p30 LL &middot; High</option>"
    "<option value='1080p30-ll-base'>&#9889; 1080p30 LL &middot; Base</option>"
    "</optgroup>"
    "</select>"
    "<select id='bitrate' title='H.264 encoder bitrate' style='display:none'>"
    "<option value='0'>Auto</option>"
    "<option value='1000000'>1 Mbps</option>"
    "<option value='1500000'>1.5 Mbps</option>"
    "<option value='2000000'>2 Mbps</option>"
    "<option value='2500000'>2.5 Mbps</option>"
    "<option value='3000000'>3 Mbps</option>"
    "<option value='3500000'>3.5 Mbps</option>"
    "<option value='4000000'>4 Mbps</option>"
    "<option value='5000000'>5 Mbps</option>"
    "<option value='6000000'>6 Mbps</option>"
    "<option value='8000000'>8 Mbps</option>"
    "<option value='10000000'>10 Mbps</option>"
    "</select>"
    "<select id='mode' title='Camera sensor mode (10-bit 1332x990 reduces CSI-2/SDRAM load)' style='display:none'>"
    "<option value='auto'>Sensor: Auto</option>"
    "<option value='1332:990:10:P'>Sensor: 10-bit 1332&times;990</option>"
    "</select>"
    "<select id='hdmi' title='Pi Zero 2 W uncompressed HDMI output (D to toggle)' style='display:none'>"
    "<option value='off'>HDMI: Off</option>"
    "<option value='720p'>HDMI: 720p</option>"
    "<option value='1080p'>HDMI: 1080p</option>"
    "</select>"
    "<button id='snap' title='Screenshot (S)'>&#128247; Snap</button>"
    "<button id='rec' title='Record / Stop (R)'>&#9679; Record</button>"
    "<button id='mbtn' title='Recordings menu (M)'>Recordings (0)</button>"
    "<button id='hide' title='Hide all controls (H)'>Hide</button>"
    "</div>"
    "<div id='menu'></div>"
    "<div id='toast'></div>"
    "<script>"
    "const v=document.getElementById('player');"
    "const presetSel=document.getElementById('preset');"
    "const brSel=document.getElementById('bitrate');"
    "const modeSel=document.getElementById('mode');"
    "const hdmiSel=document.getElementById('hdmi');"
    "const snapBtn=document.getElementById('snap');"
    "const recBtn=document.getElementById('rec');"
    "const mBtn=document.getElementById('mbtn');"
    "const hideBtn=document.getElementById('hide');"
    "const menu=document.getElementById('menu');"
    "const toast=document.getElementById('toast');"
    "let started=false,recording=false,userPaused=false,ws=null,jmuxer=null,reconn=null;"
    "let hdmiAvail=false,hdmiOn=false,hdmiBusy=false,standaloneUI=false,toastTimer=null,lastTap=0;"
    "let curFps=%d,curPreset='balanced',last720='balanced',last1080='1080p30';"
    "let lowLat=localStorage.getItem('ll')==='1';"
    "let uiHidden=/[?&](clean=1|controls=0|hide=1)/.test(location.search);"
    "const llFlip={'balanced':'720p-ll-high','720p-ll-high':'balanced',"
    "'720p-base':'low-latency','low-latency':'720p-base',"
    "'1080p':'1080p-ll-high','1080p-ll-high':'1080p',"
    "'1080p-base':'1080p-ll-base','1080p-ll-base':'1080p-base',"
    "'1080p30':'1080p30-ll-high','1080p30-ll-high':'1080p30',"
    "'1080p30-base':'1080p30-ll-base','1080p30-ll-base':'1080p30-base'};"
    "function showToast(msg){"
    "  toast.textContent=msg;toast.classList.add('show');"
    "  if(toastTimer)clearTimeout(toastTimer);"
    "  toastTimer=setTimeout(()=>toast.classList.remove('show'),1800);"
    "}"
    "function setUiHidden(h,notify){"
    "  uiHidden=!!h;"
    "  document.body.classList.toggle('ui-hidden',uiHidden);"
    "  if(uiHidden){"
    "    menu.classList.remove('open');"
    "    if(notify)showToast('Controls hidden \\u00b7 Press H, Esc, or double-click to show');"
    "  }else{"
    "    if(toastTimer){clearTimeout(toastTimer);toastTimer=null;}"
    "    toast.classList.remove('show');"
    "  }"
    "}"
    "if(uiHidden)setUiHidden(true,false);"
    "setInterval(()=>{if(!v.buffered.length)return;const end=v.buffered.end(v.buffered.length-1);"
    "const lag=end-v.currentTime;"
    "if(lowLat){"
    "  if(!started){started=true;if(!userPaused)v.play().catch(()=>{});return;}"
    "  if(!userPaused){"
    "    if(lag>0.35){v.currentTime=end-0.04;v.playbackRate=1;}"
    "    else if(lag>0.12){v.playbackRate=1.08;}"
    "    else{v.playbackRate=1;}"
    "    if(v.paused)v.play().catch(()=>{});"
    "  }"
    "}else{"
    "  v.playbackRate=1;"
    "  if(!started){if(lag>=0.8){started=true;if(!userPaused)v.play().catch(()=>{});}return;}"
    "  if(!userPaused&&lag>4.0)v.currentTime=end-1.2;"
    "  if(!userPaused&&v.paused&&lag>=0.5)v.play().catch(()=>{});"
    "}},100);"
    "function fmtSz(b){if(b<1024)return b+' B';if(b<1048576)return (b/1024).toFixed(1)+' KB';"
    "return (b/1048576).toFixed(1)+' MB';}"
    "function fmtBr(b){const m=b/1000000;return (Number.isInteger(m)?m.toFixed(0):m.toFixed(1))+' Mbps';}"
    "const hint=\"<div class='hint'>Z: Smooth / LL &middot; D: HDMI &middot; S: Snap &middot; R: Record &middot; M: Menu &middot; H: Hide UI &middot; F: Fullscreen &middot; Space: Pause &middot; L: Live</div>\";"
    "function render(d){"
    "  recording=!!d.recording;"
    "  recBtn.className=recording?'on':'';"
    "  recBtn.innerHTML=recording?'&#9632; Stop':'&#9679; Record';"
    "  mBtn.textContent='Recordings ('+d.files.length+')';"
    "  if(!d.files.length){menu.innerHTML=\"<div class='empty'>No recordings yet</div>\"+hint;return;}"
    "  menu.innerHTML=d.files.map(f=>{"
    "    const act=recording&&f.name===d.active;"
    "    return \"<div class='row'><span class='name' title='\"+f.name+\"'>\"+f.name+\"</span>\""
    "      +\"<span class='sz'>\"+fmtSz(f.size)+(act?' (REC)':'')+\"</span>\""
    "      +\"<a class='dl' href='/recordings/\"+encodeURIComponent(f.name)+\"' download>Download</a>\""
    "      +(act?'':\"<button class='del' data-n='\"+f.name+\"'>&times;</button>\")+\"</div>\";"
    "  }).join('')+hint;"
    "}"
    "function is1080(p){return p.startsWith('1080p');}"
    "function reconnectClient(){"
    "  v.playbackRate=1;"
    "  if(reconn){clearTimeout(reconn);reconn=null;}"
    "  if(ws){ws.onclose=null;ws.close();ws=null;}"
    "  if(jmuxer){jmuxer.destroy();jmuxer=null;}"
    "  start();"
    "}"
    "function renderHdmi(d){"
    "  hdmiAvail=!!d.available;hdmiOn=!!d.enabled;"
    "  if(!hdmiAvail){"
    "    hdmiSel.style.display='none';brSel.style.display='none';modeSel.style.display='none';"
    "    if(!standaloneUI){standaloneUI=true;presetSel.innerHTML=\"<option value='smooth'>Smooth</option><option value='ll'>&#9889; Low Latency</option>\";}"
    "    presetSel.value=lowLat?'ll':'smooth';"
    "    presetSel.className=lowLat?'ll':'';"
    "    return;"
    "  }"
    "  if(d.preset){curPreset=d.preset;if(is1080(curPreset))last1080=curPreset;else last720=curPreset;}"
    "  if(d.fps>0)curFps=d.fps;"
    "  lowLat=!!d.low_latency;"
    "  hdmiSel.style.display='';brSel.style.display='';modeSel.style.display='';"
    "  presetSel.value=curPreset;"
    "  presetSel.className=lowLat?'ll':'';"
    "  const brOvr=d.bitrate_override||0;"
    "  brSel.options[0].textContent=brOvr?'Auto (Preset)':'Auto ('+fmtBr(d.bitrate||2000000)+')';"
    "  if(brOvr>0&&!Array.from(brSel.options).some(o=>o.value===String(brOvr))){"
    "    let co=brSel.querySelector('option[data-c]');"
    "    if(!co){co=document.createElement('option');co.dataset.c='1';brSel.appendChild(co);}"
    "    co.value=String(brOvr);co.textContent=fmtBr(brOvr);"
    "  }"
    "  brSel.value=String(brOvr);"
    "  const sm=d.sensor_mode||'auto';"
    "  if(sm!=='auto'&&!Array.from(modeSel.options).some(o=>o.value===sm)){"
    "    let mo=modeSel.querySelector('option[data-c]');"
    "    if(!mo){mo=document.createElement('option');mo.dataset.c='1';modeSel.appendChild(mo);}"
    "    mo.value=sm;mo.textContent='Sensor: '+sm;"
    "  }"
    "  modeSel.value=sm;"
    "  modeSel.className=(sm!=='auto')?'on':'';"
    "  hdmiSel.value=!hdmiOn?'off':(is1080(curPreset)?'1080p':'720p');"
    "  hdmiSel.className=hdmiOn?'on':'';"
    "  presetSel.disabled=hdmiBusy;brSel.disabled=hdmiBusy;modeSel.disabled=hdmiBusy;hdmiSel.disabled=hdmiBusy;"
    "  hdmiSel.title='Pi Zero 2 W uncompressed HDMI: '+(hdmiOn?(is1080(curPreset)?'1080p':'720p'):'OFF')+' (D to toggle)';"
    "}"
    "async function refresh(){try{const r=await fetch('/api/recordings');if(r.ok)render(await r.json());}catch{}}"
    "async function refreshHdmi(){try{const r=await fetch('/api/hdmi');if(r.ok)renderHdmi(await r.json());}catch{}}"
    "async function applyControl(qs){"
    "  if(!hdmiAvail||hdmiBusy)return;"
    "  hdmiBusy=true;presetSel.disabled=true;brSel.disabled=true;modeSel.disabled=true;hdmiSel.disabled=true;"
    "  try{const r=await fetch('/api/control?'+qs,{method:'POST'});if(r.ok)renderHdmi(await r.json());}catch{}"
    "  setTimeout(()=>{hdmiBusy=false;refreshHdmi();if(recording)refresh();},1600);"
    "}"
    "function toggleHdmi(){applyControl('hdmi='+(hdmiOn?'0':'1'));}"
    "function toggleLL(){"
    "  if(!hdmiAvail){"
    "    lowLat=!lowLat;localStorage.setItem('ll',lowLat?'1':'0');"
    "    presetSel.value=lowLat?'ll':'smooth';presetSel.className=lowLat?'ll':'';"
    "    reconnectClient();return;"
    "  }"
    "  applyControl('preset='+encodeURIComponent(llFlip[curPreset]||'low-latency'));"
    "}"
    "presetSel.onchange=()=>{const p=presetSel.value;presetSel.blur();"
    "  if(!hdmiAvail){"
    "    const wantLL=(p==='ll');if(wantLL!==lowLat)toggleLL();"
    "    return;"
    "  }"
    "  applyControl('preset='+encodeURIComponent(p));"
    "};"
    "brSel.onchange=()=>{const b=brSel.value;brSel.blur();applyControl('bitrate='+encodeURIComponent(b));};"
    "modeSel.onchange=()=>{const m=modeSel.value;modeSel.blur();applyControl('mode='+encodeURIComponent(m));};"
    "hdmiSel.onchange=()=>{const m=hdmiSel.value;hdmiSel.blur();"
    "  if(m==='off')applyControl('hdmi=0');"
    "  else if(m==='720p')applyControl(is1080(curPreset)?('hdmi=1&preset='+last720):'hdmi=1');"
    "  else applyControl(is1080(curPreset)?'hdmi=1':('hdmi=1&preset='+last1080));"
    "};"
    "function takeSnap(){"
    "  if(!v.videoWidth||!v.videoHeight)return;"
    "  const c=document.createElement('canvas');c.width=v.videoWidth;c.height=v.videoHeight;"
    "  c.getContext('2d').drawImage(v,0,0);"
    "  const d=new Date(),p=n=>String(n).padStart(2,'0');"
    "  const fn='snap_'+d.getFullYear()+p(d.getMonth()+1)+p(d.getDate())+'_'+p(d.getHours())+p(d.getMinutes())+p(d.getSeconds())+'.png';"
    "  c.toBlob(b=>{if(!b)return;const u=URL.createObjectURL(b),a=document.createElement('a');"
    "    a.href=u;a.download=fn;a.click();setTimeout(()=>URL.revokeObjectURL(u),1000);},'image/png');"
    "}"
    "async function toggleRec(){"
    "  const r=await fetch(recording?'/api/record/stop':'/api/record/start',{method:'POST'});"
    "  if(r.ok)render(await r.json());"
    "}"
    "function toggleMenu(){menu.classList.toggle('open');if(menu.classList.contains('open'))refresh();}"
    "snapBtn.onclick=takeSnap;"
    "recBtn.onclick=toggleRec;"
    "mBtn.onclick=toggleMenu;"
    "hideBtn.onclick=()=>setUiHidden(true,true);"
    "document.addEventListener('dblclick',(e)=>{if(uiHidden){e.preventDefault();setUiHidden(false,false);}});"
    "document.addEventListener('touchend',(e)=>{if(!uiHidden)return;const now=Date.now();"
    "  if(now-lastTap<350){e.preventDefault();setUiHidden(false,false);lastTap=0;}else{lastTap=now;}},{passive:false});"
    "menu.onclick=async(e)=>{"
    "  const b=e.target.closest('.del');if(!b)return;"
    "  const r=await fetch('/api/recordings/delete/'+encodeURIComponent(b.dataset.n),{method:'POST'});"
    "  if(r.ok)render(await r.json());"
    "};"
    "window.addEventListener('keydown',(e)=>{"
    "  if(e.ctrlKey||e.metaKey||e.altKey)return;"
    "  const c=e.code,k=e.key.toLowerCase();"
    "  if(c==='KeyZ'||k==='z'){e.preventDefault();toggleLL();}"
    "  else if(c==='KeyD'||k==='d'){e.preventDefault();toggleHdmi();}"
    "  else if(c==='KeyH'||k==='h'){e.preventDefault();setUiHidden(!uiHidden,!uiHidden);}"
    "  else if(c==='KeyS'||k==='s'){e.preventDefault();takeSnap();}"
    "  else if(c==='KeyR'||k==='r'){e.preventDefault();toggleRec();}"
    "  else if(c==='KeyM'||k==='m'){e.preventDefault();if(uiHidden)setUiHidden(false,false);toggleMenu();}"
    "  else if(c==='KeyF'||k==='f'){e.preventDefault();document.fullscreenElement?document.exitFullscreen():document.documentElement.requestFullscreen().catch(()=>{});}"
    "  else if(c==='Space'){e.preventDefault();if(v.paused){userPaused=false;v.play().catch(()=>{});}else{userPaused=true;v.pause();}}"
    "  else if(c==='KeyL'||k==='l'){e.preventDefault();userPaused=false;v.playbackRate=1;if(v.buffered.length)v.currentTime=v.buffered.end(v.buffered.length-1)-(lowLat?0.04:0.5);v.play().catch(()=>{});}"
    "  else if(c==='Escape'){if(uiHidden)setUiHidden(false,false);else if(menu.classList.contains('open'))menu.classList.remove('open');}"
    "},true);"
    "setInterval(()=>{if(recording||menu.classList.contains('open'))refresh();if(hdmiAvail&&!hdmiBusy)refreshHdmi();},3000);"
    "function start(){"
    "  started=false;v.playbackRate=1;"
    "  jmuxer=new JMuxer({node:'player',mode:'video',flushingTime:lowLat?0:400,fps:curFps,debug:false});"
    "  const proto=location.protocol==='https:'?'wss://':'ws://';"
    "  ws=new WebSocket(proto+location.host+(lowLat?'/ws?ll=1':'/ws'));"
    "  ws.binaryType='arraybuffer';"
    "  ws.onmessage=(e)=>{if(jmuxer)jmuxer.feed({video:new Uint8Array(e.data)});};"
    "  ws.onclose=()=>{if(jmuxer){jmuxer.destroy();jmuxer=null;}started=false;"
    "    reconn=setTimeout(()=>refreshHdmi().finally(start),350);};"
    "}"
    "refresh();refreshHdmi().finally(start);"
    "</script></body></html>";
static char index_html[24576];
static size_t index_html_len = 0;

static int rebuild_index_html(int fps) {
    int nhtml = snprintf(index_html, sizeof(index_html), INDEX_HTML_FMT, fps);
    if (nhtml < 0 || (size_t)nhtml >= sizeof(index_html)) return -1;
    index_html_len = (size_t)nhtml;
    return 0;
}

enum ClientState { STATE_UNUSED = 0, STATE_HTTP, STATE_WS, STATE_MKV, STATE_FILE };

struct Client {
    int fd;
    enum ClientState state;
    char req[HTTP_BUF_SIZE];
    size_t req_len;
    uint8_t *tx_buf;
    size_t tx_head;
    size_t tx_len;
    int wait_keyframe;
    int low_latency;
    int mkv_header_sent;
    uint64_t mkv_t0_ms;
    uint64_t mkv_cluster_ms;
    int file_fd;
    off_t file_rem;
};

static inline int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return (flags < 0) ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void close_client(struct Client *c) {
    if (c->fd >= 0) close(c->fd);
    if (c->file_fd >= 0) close(c->file_fd);
    free(c->tx_buf);
    c->tx_buf = NULL;
    c->tx_head = 0;
    c->tx_len = 0;
    c->wait_keyframe = 0;
    c->low_latency = 0;
    c->mkv_header_sent = 0;
    c->mkv_t0_ms = 0;
    c->mkv_cluster_ms = 0;
    c->file_fd = -1;
    c->file_rem = 0;
    c->fd = -1;
    c->state = STATE_UNUSED;
    c->req_len = 0;
}

static void flush_client_tx(struct Client *c) {
    while (c->tx_len > 0) {
        ssize_t n = send(c->fd, c->tx_buf + c->tx_head, c->tx_len,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            c->tx_head += (size_t)n;
            c->tx_len -= (size_t)n;
            if (c->tx_len == 0) c->tx_head = 0;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            if (c->state == STATE_WS || c->state == STATE_MKV) {
                fprintf(stderr, "%s viewer write error\n",
                        c->state == STATE_MKV ? "MKV" : "WebSocket");
            }
            close_client(c);
            break;
        }
    }
}

static void flush_client_file(struct Client *c) {
    if (c->tx_len > 0) {
        flush_client_tx(c);
        if (c->state != STATE_FILE || c->tx_len > 0) return;
    }
    if (c->file_rem <= 0) {
        close_client(c);
        return;
    }
    size_t chunk = (c->file_rem > FILE_SEND_CHUNK) ? FILE_SEND_CHUNK : (size_t)c->file_rem;
    ssize_t n = sendfile(c->fd, c->file_fd, NULL, chunk);
    if (n > 0) {
        c->file_rem -= n;
        if (c->file_rem <= 0) close_client(c);
    } else if (n == 0) {
        close_client(c);
    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
        close_client(c);
    }
}

static void queue_client_tx(struct Client *c, const uint8_t *data, size_t len) {
    if (c->state == STATE_UNUSED || len == 0) return;
    if (c->tx_len == 0) {
        ssize_t sent = send(c->fd, data, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent == (ssize_t)len) return;
        if (sent < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                if (c->state == STATE_WS || c->state == STATE_MKV) {
                    fprintf(stderr, "%s viewer write error\n",
                            c->state == STATE_MKV ? "MKV" : "WebSocket");
                }
                close_client(c);
                return;
            }
            sent = 0;
        }
        data += (size_t)sent;
        len -= (size_t)sent;
    }

    if (c->tx_head > 0 && c->tx_head + c->tx_len + len > CLIENT_TX_BUF_SIZE) {
        memmove(c->tx_buf, c->tx_buf + c->tx_head, c->tx_len);
        c->tx_head = 0;
    }
    memcpy(c->tx_buf + c->tx_head + c->tx_len, data, len);
    c->tx_len += len;
}

static void broadcast_ws_frame(struct Client *clients, uint8_t *ws_buf,
                               size_t payload_len, int is_keyframe,
                               size_t ll_drop_thresh) {
    uint8_t *send_ptr;
    size_t send_len;

    if (payload_len <= 125) {
        ws_buf[8] = 0x82;
        ws_buf[9] = (uint8_t)payload_len;
        send_ptr = ws_buf + 8;
        send_len = payload_len + 2;
    } else if (payload_len <= 65535) {
        ws_buf[6] = 0x82;
        ws_buf[7] = 126;
        ws_buf[8] = (uint8_t)((payload_len >> 8) & 0xFF);
        ws_buf[9] = (uint8_t)(payload_len & 0xFF);
        send_ptr = ws_buf + 6;
        send_len = payload_len + 4;
    } else {
        ws_buf[0] = 0x82;
        ws_buf[1] = 127;
        uint64_t plen = (uint64_t)payload_len;
        for (int i = 0; i < 8; i++) {
            ws_buf[2 + i] = (uint8_t)((plen >> ((7 - i) * 8)) & 0xFF);
        }
        send_ptr = ws_buf;
        send_len = payload_len + 10;
    }

    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct Client *c = &clients[i];
        if (c->state != STATE_WS) continue;

        if (is_keyframe) {
            if (c->tx_len + send_len <= CLIENT_TX_BUF_SIZE) {
                c->wait_keyframe = 0;
                queue_client_tx(c, send_ptr, send_len);
            } else {
                c->wait_keyframe = 1;
            }
        } else {
            if (c->wait_keyframe) continue;
            size_t drop_thresh = c->low_latency ? ll_drop_thresh : CLIENT_DROP_THRESH;
            if (c->tx_len + send_len > drop_thresh) {
                c->wait_keyframe = 1;
                continue;
            }
            queue_client_tx(c, send_ptr, send_len);
        }
    }
}

static void broadcast_mkv_frame(struct Client *clients, struct MkvRecorder *rec,
                                const uint8_t *sps, size_t sps_len,
                                const uint8_t *pps, size_t pps_len,
                                const uint8_t *nal, size_t nal_len,
                                int is_keyframe, uint64_t ts_ms, int fps) {
    if (nal_len <= 4 || sps_len <= 4 || pps_len <= 4) return;
    const uint8_t *raw_nal = nal + 4;
    uint32_t raw_len = (uint32_t)(nal_len - 4);

    static uint8_t mkv_hdr[2560];
    size_t mkv_hdr_len = 0;

    /* 1. Optional local .mkv file recording */
    if (rec && rec->fp) {
        if (!rec->header_sent) {
            if (is_keyframe) {
                mkv_hdr_len = mkv_build_header(mkv_hdr, sps, sps_len, pps, pps_len, fps);
                if (mkv_hdr_len > 0) {
                    fwrite(mkv_hdr, 1, mkv_hdr_len, rec->fp);
                    rec->header_sent = 1;
                    rec->t0_ms = ts_ms;
                    rec->cluster_ms = 0;
                }
            }
        }
        if (rec->header_sent && (!rec->wait_keyframe || is_keyframe)) {
            rec->wait_keyframe = 0;
            uint64_t rel_ts = ts_ms - rec->t0_ms;
            int64_t delta = (int64_t)(rel_ts - rec->cluster_ms);
            if (is_keyframe || delta > 30000 || delta < 0) {
                uint8_t cl[32];
                rec->cluster_ms = rel_ts;
                size_t cl_len = mkv_build_cluster(cl, rec->cluster_ms);
                fwrite(cl, 1, cl_len, rec->fp);
                delta = 0;
            }
            uint8_t sb[16];
            size_t sb_len = mkv_build_simpleblock_hdr(sb, raw_len, (int16_t)delta, is_keyframe);
            fwrite(sb, 1, sb_len, rec->fp);
            fwrite(raw_nal, 1, raw_len, rec->fp);
        }
    }

    /* 2. Live HTTP /stream.mkv clients */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct Client *c = &clients[i];
        if (c->state != STATE_MKV) continue;

        if (is_keyframe) {
            size_t hdr_need = 0;
            if (!c->mkv_header_sent) {
                if (mkv_hdr_len == 0) {
                    mkv_hdr_len = mkv_build_header(mkv_hdr, sps, sps_len, pps, pps_len, fps);
                }
                if (mkv_hdr_len == 0) continue;
                hdr_need = mkv_hdr_len;
            }
            uint64_t cluster_ts = c->mkv_header_sent ? (ts_ms - c->mkv_t0_ms) : 0;
            uint8_t cl[32], sb[16];
            size_t cl_len = mkv_build_cluster(cl, cluster_ts);
            size_t sb_len = mkv_build_simpleblock_hdr(sb, raw_len, 0, 1);
            size_t total = hdr_need + cl_len + sb_len + raw_len;

            if (c->tx_len + total <= CLIENT_TX_BUF_SIZE) {
                if (!c->mkv_header_sent) {
                    c->mkv_t0_ms = ts_ms;
                    c->mkv_header_sent = 1;
                    queue_client_tx(c, mkv_hdr, mkv_hdr_len);
                }
                c->mkv_cluster_ms = cluster_ts;
                c->wait_keyframe = 0;
                queue_client_tx(c, cl, cl_len);
                queue_client_tx(c, sb, sb_len);
                queue_client_tx(c, raw_nal, raw_len);
            } else {
                c->wait_keyframe = 1;
            }
        } else {
            if (c->wait_keyframe || !c->mkv_header_sent) continue;
            uint64_t rel_ts = ts_ms - c->mkv_t0_ms;
            int64_t delta = (int64_t)(rel_ts - c->mkv_cluster_ms);
            uint8_t cl[32], sb[16];
            size_t cl_len = 0;
            if (delta > 30000 || delta < 0) {
                cl_len = mkv_build_cluster(cl, rel_ts);
                delta = 0;
            }
            size_t sb_len = mkv_build_simpleblock_hdr(sb, raw_len, (int16_t)delta, 0);
            size_t total = cl_len + sb_len + raw_len;

            if (c->tx_len + total > CLIENT_DROP_THRESH) {
                c->wait_keyframe = 1;
                continue;
            }
            if (cl_len > 0) {
                c->mkv_cluster_ms = rel_ts;
                queue_client_tx(c, cl, cl_len);
            }
            queue_client_tx(c, sb, sb_len);
            queue_client_tx(c, raw_nal, raw_len);
        }
    }
}

static ssize_t find_start_code(const uint8_t *buf, size_t len, size_t from) {
    while (from + 4 <= len) {
        const uint8_t *p = memchr(buf + from, 0, len - from - 3);
        if (!p) return -1;
        size_t idx = (size_t)(p - buf);
        if (buf[idx + 1] == 0 && buf[idx + 2] == 0 && buf[idx + 3] == 1) {
            return (ssize_t)idx;
        }
        from = idx + 1;
    }
    return -1;
}

static void process_nal(struct Client *clients, struct MkvRecorder *rec,
                        const uint8_t *nal, size_t nal_len, int fps,
                        size_t ll_drop_thresh) {
    static uint8_t sps[MAX_PARAM_SIZE];
    static uint8_t pps[MAX_PARAM_SIZE];
    static size_t sps_len = 0;
    static size_t pps_len = 0;
    static uint8_t ws_buf[10 + NAL_BUF_SIZE + 2 * MAX_PARAM_SIZE] __attribute__((aligned(64)));

    if (g_reset_params) {
        sps_len = 0;
        pps_len = 0;
        g_reset_params = 0;
    }

    if (nal_len < 5) return;
    uint8_t nal_type = nal[4] & 0x1F;

    if (nal_type == 7) {
        if (nal_len <= MAX_PARAM_SIZE) {
            memcpy(sps, nal, nal_len);
            sps_len = nal_len;
        }
    } else if (nal_type == 8) {
        if (nal_len <= MAX_PARAM_SIZE) {
            memcpy(pps, nal, nal_len);
            pps_len = nal_len;
        }
    } else if (nal_type == 5) {
        if (sps_len == 0 || pps_len == 0) return;
        size_t total = sps_len + pps_len + nal_len;
        if (total > NAL_BUF_SIZE) return;
        uint64_t ts_ms = now_ms();
        uint8_t *dst = ws_buf + 10;
        memcpy(dst, sps, sps_len);
        memcpy(dst + sps_len, pps, pps_len);
        memcpy(dst + sps_len + pps_len, nal, nal_len);
        broadcast_ws_frame(clients, ws_buf, total, 1, ll_drop_thresh);
        broadcast_mkv_frame(clients, rec, sps, sps_len, pps, pps_len,
                            nal, nal_len, 1, ts_ms, fps);
    } else if (nal_type == 1) {
        if (nal_len > NAL_BUF_SIZE) return;
        uint64_t ts_ms = now_ms();
        memcpy(ws_buf + 10, nal, nal_len);
        broadcast_ws_frame(clients, ws_buf, nal_len, 0, ll_drop_thresh);
        broadcast_mkv_frame(clients, rec, sps, sps_len, pps, pps_len,
                            nal, nal_len, 0, ts_ms, fps);
    }
}

static void send_json_resp(struct Client *c, const char *json, size_t len) {
    char hdr[256];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json\r\n"
        "Cache-Control: no-store\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n", len);
    send(c->fd, hdr, (size_t)hlen, MSG_NOSIGNAL | MSG_DONTWAIT);
    send(c->fd, json, len, MSG_NOSIGNAL | MSG_DONTWAIT);
    close_client(c);
}

static void send_status(struct Client *c, const char *status) {
    char hdr[128];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", status);
    send(c->fd, hdr, (size_t)hlen, MSG_NOSIGNAL | MSG_DONTWAIT);
    close_client(c);
}

static int extract_url_token(const char *start, char *out, size_t out_sz) {
    size_t i = 0;
    while (start[i] && start[i] != ' ' && start[i] != '?' &&
           start[i] != '\r' && start[i] != '\n') {
        if (i + 1 >= out_sz) return -1;
        out[i] = start[i];
        i++;
    }
    out[i] = '\0';
    return (i > 0) ? 0 : -1;
}

struct PresetInfo {
    const char *id;
    int width;
    int height;
    int fps;
    int bitrate;
    int low_latency;
};

static const struct PresetInfo PRESETS[] = {
    {"balanced",        1280,  720, 25, 2000000, 0},
    {"720p-base",       1280,  720, 25, 2200000, 0},
    {"720p-ll-high",    1280,  720, 30, 2000000, 1},
    {"low-latency",     1280,  720, 30, 2200000, 1},
    {"1080p",           1920, 1080, 25, 2500000, 0},
    {"1080p-base",      1920, 1080, 25, 3000000, 0},
    {"1080p-ll-high",   1920, 1080, 25, 2800000, 1},
    {"1080p-ll-base",   1920, 1080, 25, 3200000, 1},
    {"1080p30",         1920, 1080, 30, 3500000, 0},
    {"1080p30-base",    1920, 1080, 30, 4000000, 0},
    {"1080p30-ll-high", 1920, 1080, 30, 3500000, 1},
    {"1080p30-ll-base", 1920, 1080, 30, 4000000, 1},
};
#define NUM_PRESETS ((int)(sizeof(PRESETS) / sizeof(PRESETS[0])))

static int find_preset_idx(const char *name) {
    if (!name || !name[0]) return -1;
    for (int i = 0; i < NUM_PRESETS; i++) {
        if (strcmp(PRESETS[i].id, name) == 0) return i;
    }
    return -1;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_query_param(const char *req, const char *key,
                             char *out, size_t out_sz) {
    const char *sp1 = strchr(req, ' ');
    if (!sp1) return -1;
    const char *sp2 = strchr(sp1 + 1, ' ');
    const char *q = strchr(sp1 + 1, '?');
    if (!q || (sp2 && q > sp2)) return -1;
    size_t klen = strlen(key);
    const char *p = q + 1;
    while (*p && *p != ' ' && *p != '\r' && *p != '\n') {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            size_t i = 0;
            while (*p && *p != '&' && *p != ' ' && *p != '\r' && *p != '\n') {
                if (i + 1 >= out_sz) return -1;
                if (*p == '%' && p[1] && p[2]) {
                    int hi = hex_val(p[1]), lo = hex_val(p[2]);
                    if (hi >= 0 && lo >= 0) {
                        out[i++] = (char)((hi << 4) | lo);
                        p += 3;
                        continue;
                    }
                }
                out[i++] = *p++;
            }
            out[i] = '\0';
            return (i > 0) ? 0 : -1;
        }
        while (*p && *p != '&' && *p != ' ' && *p != '\r' && *p != '\n') p++;
        if (*p == '&') p++;
    }
    return -1;
}

static int is_valid_sensor_mode(const char *s) {
    if (!s || !s[0]) return 0;
    if (strcmp(s, "auto") == 0) return 1;
    size_t len = strlen(s);
    if (len < 3 || len >= 32) return 0;
    int has_colon = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == ':') {
            has_colon = 1;
        } else if (!((c >= '0' && c <= '9') || c == 'P' || c == 'U')) {
            return 0;
        }
    }
    return has_colon;
}

struct HdmiCtrl {
    pid_t ctrl_pid;
    const char *cmd_path;
    const char *state_path;
    int available;
    int enabled;
    int preset_idx;
    int fps;
    int bitrate;
    int bitrate_override;
    char sensor_mode[32];
    uint64_t last_switch_ms;
};

static size_t ctrl_ll_drop_thresh(const struct HdmiCtrl *hdmi) {
    if (hdmi->bitrate >= 6000000) return LOW_LAT_HIGH_BR_DROP_THRESH;
    if (hdmi->bitrate >= 3000000 || PRESETS[hdmi->preset_idx].height >= 1080) {
        return LOW_LAT_1080_DROP_THRESH;
    }
    return LOW_LAT_DROP_THRESH;
}

static void hdmi_sync_state(struct HdmiCtrl *hdmi) {
    if (!hdmi->available || !hdmi->state_path) return;
    if (hdmi->last_switch_ms && (now_ms() - hdmi->last_switch_ms) < 1500) return;
    FILE *fp = fopen(hdmi->state_path, "r");
    if (!fp) return;
    int on = -1;
    char pname[32] = {0};
    int sfps = 0, sbr = 0, sbrovr = 0;
    char smode[32] = {0};
    int got = fscanf(fp, "%d %31s %d %d %d %31s", &on, pname, &sfps, &sbr, &sbrovr, smode);
    fclose(fp);
    if (got >= 1 && (on == 0 || on == 1)) hdmi->enabled = on;
    if (got >= 2) {
        int idx = find_preset_idx(pname);
        if (idx >= 0) hdmi->preset_idx = idx;
    }
    if (got >= 3 && sfps > 0 && sfps != hdmi->fps) {
        hdmi->fps = sfps;
        rebuild_index_html(hdmi->fps);
    }
    if (got >= 4 && sbr > 0) hdmi->bitrate = sbr;
    if (got >= 5 && sbrovr >= 0) hdmi->bitrate_override = sbrovr;
    if (got >= 6 && is_valid_sensor_mode(smode)) {
        snprintf(hdmi->sensor_mode, sizeof(hdmi->sensor_mode), "%s", smode);
    }
}

static size_t hdmi_status_json(struct HdmiCtrl *hdmi, char *buf, size_t sz) {
    hdmi_sync_state(hdmi);
    const struct PresetInfo *p = &PRESETS[hdmi->preset_idx];
    int eff_br = (hdmi->bitrate > 0) ? hdmi->bitrate : p->bitrate;
    const char *smode = hdmi->sensor_mode[0] ? hdmi->sensor_mode : "auto";
    int n = snprintf(buf, sz,
        "{\"available\":%s,\"enabled\":%s,\"preset\":\"%s\",\"width\":%d,\"height\":%d,"
        "\"fps\":%d,\"low_latency\":%s,\"bitrate\":%d,\"bitrate_override\":%d,\"sensor_mode\":\"%s\"}",
        hdmi->available ? "true" : "false",
        hdmi->enabled ? "true" : "false",
        p->id, p->width, p->height, hdmi->fps,
        p->low_latency ? "true" : "false",
        eff_br, hdmi->bitrate_override, smode);
    return (n > 0 && (size_t)n < sz) ? (size_t)n : 0;
}

static void ctrl_apply(struct HdmiCtrl *hdmi, int want_hdmi, int want_preset,
                       int want_bitrate, const char *want_mode,
                       struct Client *clients, struct MkvRecorder *rec) {
    if (!hdmi->available || hdmi->ctrl_pid <= 0 || !hdmi->cmd_path) return;
    int new_hdmi = (want_hdmi == 0 || want_hdmi == 1) ? want_hdmi : hdmi->enabled;
    int new_preset = (want_preset >= 0 && want_preset < NUM_PRESETS) ? want_preset : hdmi->preset_idx;
    int new_br_ovr = hdmi->bitrate_override;
    if (want_bitrate == 0) {
        new_br_ovr = 0;
    } else if (want_bitrate >= 250000 && want_bitrate <= 25000000) {
        new_br_ovr = want_bitrate;
    }
    int new_br = (new_br_ovr > 0) ? new_br_ovr : PRESETS[new_preset].bitrate;
    const char *cur_mode = hdmi->sensor_mode[0] ? hdmi->sensor_mode : "auto";
    const char *new_mode = cur_mode;
    if (want_mode && want_mode[0]) {
        if (strcmp(want_mode, "10bit") == 0) {
            new_mode = "1332:990:10:P";
        } else if (is_valid_sensor_mode(want_mode)) {
            new_mode = want_mode;
        }
    }
    int hdmi_changed = (new_hdmi != hdmi->enabled);
    int preset_changed = (new_preset != hdmi->preset_idx);
    int br_changed = (new_br != hdmi->bitrate || new_br_ovr != hdmi->bitrate_override);
    int mode_changed = (strcmp(new_mode, cur_mode) != 0);
    if (!hdmi_changed && !preset_changed && !br_changed && !mode_changed) return;

    char tmp_path[512];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", hdmi->cmd_path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) return;
    FILE *fp = fopen(tmp_path, "w");
    if (!fp) return;
    fprintf(fp, "%d %s %d %s\n", new_hdmi, PRESETS[new_preset].id, new_br_ovr, new_mode);
    fclose(fp);
    if (rename(tmp_path, hdmi->cmd_path) != 0) {
        unlink(tmp_path);
        return;
    }

    if (kill(hdmi->ctrl_pid, SIGUSR1) == 0) {
        hdmi->enabled = new_hdmi;
        hdmi->preset_idx = new_preset;
        hdmi->bitrate_override = new_br_ovr;
        hdmi->bitrate = new_br;
        if (mode_changed) {
            snprintf(hdmi->sensor_mode, sizeof(hdmi->sensor_mode), "%s", new_mode);
        }
        hdmi->last_switch_ms = now_ms();
        g_stream_muted = 1;
        g_stream_ready = 0;
        g_mute_since_ms = hdmi->last_switch_ms;
        g_reset_params = 1;
        if (preset_changed) {
            hdmi->fps = PRESETS[new_preset].fps;
            rebuild_index_html(hdmi->fps);
        }
        /* Reconnect WS/MKV viewers so JMuxer/players start a fresh MSE/avcC
         * session for the restarted rpicam-vid bitstream (prevents black lines
         * and macroblock corruption when bitrate, preset, mode, or HDMI changes). */
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].state == STATE_WS || clients[i].state == STATE_MKV) {
                close_client(&clients[i]);
            }
        }
        if (rec && rec->fp) {
            if (preset_changed || br_changed || mode_changed) {
                mkv_rec_stop(rec);
                mkv_rec_start(rec);
            } else {
                rec->wait_keyframe = 1;
            }
        }
        fprintf(stderr, "Control updated: preset=%s (%dx%d@%dfps) bitrate=%d mode=%s hdmi=%s\n",
                PRESETS[new_preset].id, PRESETS[new_preset].width,
                PRESETS[new_preset].height, hdmi->fps, hdmi->bitrate,
                hdmi->sensor_mode, new_hdmi ? "ON (-f)" : "OFF (-n)");
    }
}

static void handle_http(struct Client *c, struct Client *clients,
                        struct MkvRecorder *rec, struct HdmiCtrl *hdmi) {
    ssize_t n = recv(c->fd, c->req + c->req_len, sizeof(c->req) - 1 - c->req_len, 0);
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        close_client(c);
        return;
    }
    c->req_len += (size_t)n;
    c->req[c->req_len] = '\0';

    if (!strstr(c->req, "\r\n\r\n")) {
        if (c->req_len >= sizeof(c->req) - 1) close_client(c);
        return;
    }

    if (strncmp(c->req, "GET /ws", 7) == 0) {
        char *key_hdr = strcasestr(c->req, "Sec-WebSocket-Key:");
        if (!key_hdr) { close_client(c); return; }
        key_hdr += 18;
        while (*key_hdr == ' ') key_hdr++;
        char *key_end = strstr(key_hdr, "\r\n");
        if (!key_end || (key_end - key_hdr) > 64) { close_client(c); return; }

        char combined[128];
        size_t klen = (size_t)(key_end - key_hdr);
        memcpy(combined, key_hdr, klen);
        memcpy(combined + klen, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", 37);

        uint8_t digest[20];
        char accept_b64[32];
        sha1((uint8_t *)combined, klen + 36, digest);
        base64_encode(digest, 20, accept_b64);

        c->tx_buf = malloc(CLIENT_TX_BUF_SIZE);
        if (!c->tx_buf) { close_client(c); return; }
        c->tx_head = 0;
        c->tx_len = 0;
        c->wait_keyframe = 1;
        c->low_latency = (strncmp(c->req, "GET /ws?ll=1", 12) == 0);
        if (c->low_latency) {
            int ll_sndbuf = (int)ctrl_ll_drop_thresh(hdmi);
            int tos = 0x10; /* IPTOS_LOWDELAY */
            setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &ll_sndbuf, sizeof(ll_sndbuf));
            setsockopt(c->fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
#ifdef TCP_NOTSENT_LOWAT
            int lowat = LOW_LAT_NOTSENT_LOWAT;
            setsockopt(c->fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat));
#endif
        }

        char resp[256];
        int rlen = snprintf(resp, sizeof(resp),
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: %s\r\n\r\n", accept_b64);
        send(c->fd, resp, (size_t)rlen, MSG_NOSIGNAL | MSG_DONTWAIT);
        c->state = STATE_WS;
        fprintf(stderr, "WebSocket viewer connected%s\n",
                c->low_latency ? " (low-latency)" : "");
    } else if (strncmp(c->req, "GET /stream.mkv", 15) == 0) {
        c->tx_buf = malloc(CLIENT_TX_BUF_SIZE);
        if (!c->tx_buf) { close_client(c); return; }
        c->tx_head = 0;
        c->tx_len = 0;
        c->wait_keyframe = 1;
        c->mkv_header_sent = 0;
        c->mkv_t0_ms = 0;
        c->mkv_cluster_ms = 0;

        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: video/x-matroska\r\n"
            "Cache-Control: no-cache, no-store\r\n"
            "Connection: close\r\n\r\n");
        c->state = STATE_MKV;
        queue_client_tx(c, (const uint8_t *)hdr, (size_t)hlen);
        fprintf(stderr, "MKV viewer connected\n");
    } else if (strncmp(c->req, "GET /api/hdmi", 13) == 0 ||
               strncmp(c->req, "GET /api/control", 16) == 0) {
        char json[384];
        size_t jlen = hdmi_status_json(hdmi, json, sizeof(json));
        send_json_resp(c, json, jlen);
    } else if (strncmp(c->req, "POST /api/control", 17) == 0) {
        int want_hdmi = -1, want_preset = -1, want_bitrate = -1;
        char val[32];
        char want_mode[32] = {0};
        if (parse_query_param(c->req, "hdmi", val, sizeof(val)) == 0) {
            if (strcmp(val, "1") == 0 || strcmp(val, "on") == 0) want_hdmi = 1;
            else if (strcmp(val, "0") == 0 || strcmp(val, "off") == 0) want_hdmi = 0;
        }
        if (parse_query_param(c->req, "preset", val, sizeof(val)) == 0) {
            want_preset = find_preset_idx(val);
        }
        if (parse_query_param(c->req, "bitrate", val, sizeof(val)) == 0) {
            char *endp = NULL;
            long b = strtol(val, &endp, 10);
            if (endp && *endp == '\0' && (b == 0 || (b >= 250000 && b <= 25000000))) {
                want_bitrate = (int)b;
            }
        }
        if (parse_query_param(c->req, "mode", val, sizeof(val)) == 0) {
            snprintf(want_mode, sizeof(want_mode), "%s", val);
        }
        ctrl_apply(hdmi, want_hdmi, want_preset, want_bitrate,
                   want_mode[0] ? want_mode : NULL, clients, rec);
        char json[384];
        size_t jlen = hdmi_status_json(hdmi, json, sizeof(json));
        send_json_resp(c, json, jlen);
    } else if (strncmp(c->req, "POST /api/hdmi/on", 17) == 0) {
        ctrl_apply(hdmi, 1, -1, -1, NULL, clients, rec);
        char json[384];
        size_t jlen = hdmi_status_json(hdmi, json, sizeof(json));
        send_json_resp(c, json, jlen);
    } else if (strncmp(c->req, "POST /api/hdmi/off", 18) == 0) {
        ctrl_apply(hdmi, 0, -1, -1, NULL, clients, rec);
        char json[384];
        size_t jlen = hdmi_status_json(hdmi, json, sizeof(json));
        send_json_resp(c, json, jlen);
    } else if (strncmp(c->req, "POST /api/preset/", 17) == 0) {
        char pname[32];
        if (extract_url_token(c->req + 17, pname, sizeof(pname)) == 0) {
            int pidx = find_preset_idx(pname);
            if (pidx >= 0) ctrl_apply(hdmi, -1, pidx, -1, NULL, clients, rec);
        }
        char json[384];
        size_t jlen = hdmi_status_json(hdmi, json, sizeof(json));
        send_json_resp(c, json, jlen);
    } else if (strncmp(c->req, "POST /api/record/start", 22) == 0) {
        mkv_rec_start(rec);
        static char json[16384];
        size_t jlen = mkv_list_json(rec, json, sizeof(json));
        send_json_resp(c, json, jlen);
    } else if (strncmp(c->req, "POST /api/record/stop", 21) == 0) {
        mkv_rec_stop(rec);
        static char json[16384];
        size_t jlen = mkv_list_json(rec, json, sizeof(json));
        send_json_resp(c, json, jlen);
    } else if (strncmp(c->req, "GET /api/recordings", 19) == 0) {
        static char json[16384];
        size_t jlen = mkv_list_json(rec, json, sizeof(json));
        send_json_resp(c, json, jlen);
    } else if (strncmp(c->req, "POST /api/recordings/delete/", 28) == 0) {
        char name[128];
        if (extract_url_token(c->req + 28, name, sizeof(name)) == 0 &&
            mkv_is_safe_name(name) &&
            !(rec->fp && strcmp(name, rec->active_name) == 0)) {
            char path[400];
            snprintf(path, sizeof(path), "%s/%s", rec->dir, name);
            unlink(path);
        }
        static char json[16384];
        size_t jlen = mkv_list_json(rec, json, sizeof(json));
        send_json_resp(c, json, jlen);
    } else if (strncmp(c->req, "GET /recordings/", 16) == 0) {
        char name[128];
        if (extract_url_token(c->req + 16, name, sizeof(name)) != 0 ||
            !mkv_is_safe_name(name)) {
            send_status(c, "400 Bad Request");
            return;
        }
        if (rec->fp && strcmp(name, rec->active_name) == 0) fflush(rec->fp);
        char path[400];
        snprintf(path, sizeof(path), "%s/%s", rec->dir, name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            send_status(c, "404 Not Found");
            return;
        }
        struct stat st;
        if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
            close(fd);
            send_status(c, "404 Not Found");
            return;
        }
        c->tx_buf = malloc(1024);
        if (!c->tx_buf) {
            close(fd);
            close_client(c);
            return;
        }
        c->tx_head = 0;
        c->tx_len = 0;
        c->file_fd = fd;
        c->file_rem = st.st_size;
        c->state = STATE_FILE;
        char hdr[512];
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: video/x-matroska\r\n"
            "Content-Disposition: attachment; filename=\"%s\"\r\n"
            "Content-Length: %llu\r\n"
            "Connection: close\r\n\r\n",
            name, (unsigned long long)st.st_size);
        queue_client_tx(c, (const uint8_t *)hdr, (size_t)hlen);
    } else if (strncmp(c->req, "GET /jmuxer.min.js", 18) == 0) {
        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/javascript\r\n"
            "Content-Encoding: gzip\r\n"
            "Cache-Control: public, max-age=86400\r\n"
            "Content-Length: %u\r\n"
            "Connection: close\r\n\r\n", jmuxer_min_js_gz_len);
        send(c->fd, hdr, (size_t)hlen, MSG_NOSIGNAL | MSG_DONTWAIT);
        send(c->fd, jmuxer_min_js_gz, jmuxer_min_js_gz_len, MSG_NOSIGNAL | MSG_DONTWAIT);
        close_client(c);
    } else {
        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/html\r\n"
            "Cache-Control: no-store\r\n"
            "Content-Length: %zu\r\n"
            "Connection: close\r\n\r\n", index_html_len);
        send(c->fd, hdr, (size_t)hlen, MSG_NOSIGNAL | MSG_DONTWAIT);
        send(c->fd, index_html, index_html_len, MSG_NOSIGNAL | MSG_DONTWAIT);
        close_client(c);
    }
}

int main(int argc, char *argv[]) {
    int port = (argc > 1) ? atoi(argv[1]) : 8080;
    int fps = (argc > 2 && atoi(argv[2]) > 0) ? atoi(argv[2]) : 30;
    const char *record_arg = (argc > 3 && argv[3][0] != '\0') ? argv[3] : NULL;

    if (rebuild_index_html(fps) < 0) return 1;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGUSR1, on_stream_ready);

    struct MkvRecorder rec;
    if (mkv_rec_init(&rec, record_arg) < 0) return 1;

    struct HdmiCtrl hdmi = {0};
    hdmi.fps = fps;
    hdmi.bitrate = PRESETS[0].bitrate;
    snprintf(hdmi.sensor_mode, sizeof(hdmi.sensor_mode), "auto");
    const char *ctrl_pid_env = getenv("TINYSTREAMER_CTRL_PID");
    const char *ctrl_cmd_env = getenv("TINYSTREAMER_CTRL_CMD");
    const char *ctrl_state_env = getenv("TINYSTREAMER_CTRL_STATE");
    const char *hdmi_init_env = getenv("TINYSTREAMER_HDMI_INIT");
    const char *preset_init_env = getenv("TINYSTREAMER_PRESET_INIT");
    const char *bitrate_init_env = getenv("TINYSTREAMER_BITRATE_INIT");
    const char *bitrate_ovr_env = getenv("TINYSTREAMER_BITRATE_OVERRIDE");
    const char *mode_init_env = getenv("TINYSTREAMER_MODE_INIT");
    if (ctrl_pid_env && atoi(ctrl_pid_env) > 0 && ctrl_cmd_env && ctrl_cmd_env[0]) {
        hdmi.ctrl_pid = (pid_t)atoi(ctrl_pid_env);
        hdmi.available = 1;
        hdmi.cmd_path = ctrl_cmd_env;
        hdmi.state_path = (ctrl_state_env && ctrl_state_env[0]) ? ctrl_state_env : NULL;
        hdmi.enabled = (hdmi_init_env && atoi(hdmi_init_env) != 0) ? 1 : 0;
        int pidx = find_preset_idx(preset_init_env);
        hdmi.preset_idx = (pidx >= 0) ? pidx : 0;
        hdmi.bitrate = (bitrate_init_env && atoi(bitrate_init_env) > 0)
            ? atoi(bitrate_init_env) : PRESETS[hdmi.preset_idx].bitrate;
        hdmi.bitrate_override = (bitrate_ovr_env && atoi(bitrate_ovr_env) > 0)
            ? atoi(bitrate_ovr_env) : 0;
        if (mode_init_env && is_valid_sensor_mode(mode_init_env)) {
            snprintf(hdmi.sensor_mode, sizeof(hdmi.sensor_mode), "%s", mode_init_env);
        }
    }

    fcntl(STDIN_FILENO, F_SETPIPE_SZ, PIPE_BUF_BYTES);
    set_nonblocking(STDIN_FILENO);

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        mkv_rec_stop(&rec);
        return 1;
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    set_nonblocking(listen_fd);

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(listen_fd, 8) < 0) {
        perror("bind/listen");
        close(listen_fd);
        mkv_rec_stop(&rec);
        return 1;
    }

    struct Client clients[MAX_CLIENTS];
    memset(clients, 0, sizeof(clients));
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].file_fd = -1;
        clients[i].state = STATE_UNUSED;
    }

    static uint8_t nal_buf[NAL_BUF_SIZE] __attribute__((aligned(64)));
    size_t nal_buf_len = 0;
    fprintf(stderr,
        "ws_h264_server listening on http://0.0.0.0:%d\n"
        "  settings:  fps=%d max_clients=%d jmuxer=embedded preset=%s mode=%s hdmi=%s rec_dir=%s active=%s\n"
        "  endpoints: / (player), /ws (WebSocket H.264), /stream.mkv (Matroska), /api/control, /recordings/\n"
        "  buffers:   pipe=%dKB sndbuf=%dKB nal=%dKB tx=%dKB drop_thresh=%dKB\n",
        port, hdmi.fps, MAX_CLIENTS,
        PRESETS[hdmi.preset_idx].id, hdmi.sensor_mode,
        hdmi.available ? (hdmi.enabled ? "on" : "off") : "unavailable",
        rec.dir, rec.fp ? rec.active_name : "none",
        PIPE_BUF_BYTES / 1024, SOCK_SNDBUF_BYTES / 1024,
        NAL_BUF_SIZE / 1024, CLIENT_TX_BUF_SIZE / 1024,
        CLIENT_DROP_THRESH / 1024);

    while (g_running) {
        struct pollfd pfds[2 + MAX_CLIENTS];
        int nfds = 0;
        pfds[nfds++] = (struct pollfd){.fd = STDIN_FILENO, .events = POLLIN};
        pfds[nfds++] = (struct pollfd){.fd = listen_fd, .events = POLLIN};

        int client_map[MAX_CLIENTS];
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].state != STATE_UNUSED) {
                short ev = POLLIN;
                if (clients[i].tx_len > 0 || clients[i].state == STATE_FILE) ev |= POLLOUT;
                client_map[nfds - 2] = i;
                pfds[nfds++] = (struct pollfd){.fd = clients[i].fd, .events = ev};
            }
        }

        if (g_stream_ready || (g_stream_muted && (now_ms() - g_mute_since_ms) > 2500)) {
            uint8_t drain[16384];
            while (read(STDIN_FILENO, drain, sizeof(drain)) > 0) {}
            nal_buf_len = 0;
            g_reset_params = 1;
            g_stream_muted = 0;
            g_stream_ready = 0;
        }

        if (poll(pfds, (nfds_t)nfds, g_stream_muted ? 200 : -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }

        /* Accept new connections */
        if (pfds[1].revents & POLLIN) {
            while (1) {
                int cfd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK);
                if (cfd < 0) break;

                int nodelay = 1;
                int sndbuf = SOCK_SNDBUF_BYTES;
                setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
                setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
#ifdef TCP_CONGESTION
                setsockopt(cfd, IPPROTO_TCP, TCP_CONGESTION, "bbr", 3);
#endif

                int placed = 0;
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (clients[i].state == STATE_UNUSED) {
                        clients[i].fd = cfd;
                        clients[i].file_fd = -1;
                        clients[i].state = STATE_HTTP;
                        clients[i].req_len = 0;
                        placed = 1;
                        break;
                    }
                }
                if (!placed) close(cfd);
            }
        }

        /* Handle HTTP handshakes, disconnects, and queued writes / file downloads */
        for (int p = 2; p < nfds; p++) {
            int idx = client_map[p - 2];
            if (pfds[p].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (clients[idx].state == STATE_HTTP) {
                    handle_http(&clients[idx], clients, &rec, &hdmi);
                } else if (clients[idx].state == STATE_WS ||
                           clients[idx].state == STATE_MKV ||
                           clients[idx].state == STATE_FILE) {
                    uint8_t sink[256];
                    ssize_t r = recv(clients[idx].fd, sink, sizeof(sink), 0);
                    if (r <= 0 && !(r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
                        if (clients[idx].state == STATE_WS || clients[idx].state == STATE_MKV) {
                            fprintf(stderr, "%s viewer disconnected\n",
                                    clients[idx].state == STATE_MKV ? "MKV" : "WebSocket");
                        }
                        close_client(&clients[idx]);
                    }
                }
            }
            if (pfds[p].revents & POLLOUT) {
                if (clients[idx].state == STATE_WS || clients[idx].state == STATE_MKV) {
                    flush_client_tx(&clients[idx]);
                } else if (clients[idx].state == STATE_FILE) {
                    flush_client_file(&clients[idx]);
                }
            }
        }

        /* Read raw H.264 from stdin, frame Annex-B NALs, and broadcast */
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            if (g_stream_muted) {
                uint8_t drain[16384];
                ssize_t dn = read(STDIN_FILENO, drain, sizeof(drain));
                if (dn == 0) break;
                nal_buf_len = 0;
                continue;
            }
            if (nal_buf_len >= NAL_BUF_SIZE) nal_buf_len = 0;
            ssize_t n = read(STDIN_FILENO, nal_buf + nal_buf_len,
                             NAL_BUF_SIZE - nal_buf_len);
            if (n == 0) break;
            if (n < 0) continue;
            nal_buf_len += (size_t)n;

            ssize_t s = find_start_code(nal_buf, nal_buf_len, 0);
            if (s < 0) {
                if (nal_buf_len > 3) {
                    memmove(nal_buf, nal_buf + nal_buf_len - 3, 3);
                    nal_buf_len = 3;
                }
            } else {
                ssize_t next;
                size_t ll_thresh = ctrl_ll_drop_thresh(&hdmi);
                while ((next = find_start_code(nal_buf, nal_buf_len, (size_t)s + 4)) >= 0) {
                    process_nal(clients, &rec, nal_buf + s, (size_t)(next - s),
                                hdmi.fps, ll_thresh);
                    s = next;
                }
                size_t rem = nal_buf_len - (size_t)s;
                if (s > 0 && rem > 0) memmove(nal_buf, nal_buf + s, rem);
                nal_buf_len = rem;
            }
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++) close_client(&clients[i]);
    close(listen_fd);
    mkv_rec_stop(&rec);
    return 0;
}
