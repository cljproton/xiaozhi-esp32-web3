#include "web3_internal.h"
#include "fs_icons.h"

#include <cJSON.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>
#include <nvs.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>

namespace {

constexpr const char* kTag = "web3_web";
constexpr uint16_t kPort = 8080;  // 避开 esp-wifi-connect 配网页面的 80 端口
constexpr const char* kNvsNamespace = "web3";
constexpr const char* kNvsPinKey = "pin";
constexpr const char* kNvsPinCustomKey = "pin_custom";

std::string g_expected_pin;   // 登录凭证：配对码
std::string g_session_token;  // 当前会话 cookie 值
int64_t g_pin_visible_until_ms = 0;  // 非自定义初始码仅启动后短时显示

const char kLoginPage[] = R"HTML(<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>XiaoZhi Web3 Vault · Login</title>
<style>
:root{--bg:#0a0d10;--card:#141a20;--line:#26303a;--text:#e8efe8;--muted:#8a9690;--accent:#8cff6b;--danger:#ff6f6a}
*{box-sizing:border-box}
body{margin:0;min-height:100vh;display:grid;place-items:center;color:var(--text);font-family:"PingFang SC","Noto Sans SC",system-ui,sans-serif;
 background:radial-gradient(900px 500px at 50% -10%,rgba(140,255,107,.12),transparent),linear-gradient(180deg,#0a0d10,#0b1014)}
.box{width:min(360px,90vw);background:linear-gradient(180deg,rgba(255,255,255,.03),transparent);border:1px solid var(--line);border-radius:18px;padding:28px;box-shadow:0 20px 60px rgba(0,0,0,.4)}
.logo{width:48px;height:48px;border-radius:14px;background:rgba(140,255,107,.12);border:1px solid rgba(140,255,107,.35);display:grid;place-items:center;color:var(--accent);font-weight:700;font-family:monospace;margin:0 auto 16px}
h1{font-size:20px;margin:0 0 6px;text-align:center}
p{color:var(--muted);font-size:13px;text-align:center;margin:0 0 22px;line-height:1.6}
label{display:block;font-size:12px;color:#b8c3bd;margin:0 0 8px}
input{width:100%;background:#0d1216;color:var(--text);border:1px solid #2a343d;border-radius:12px;padding:14px;font-size:20px;letter-spacing:.3em;text-align:center;outline:none;font-family:monospace}
input:focus{border-color:rgba(140,255,107,.55);box-shadow:0 0 0 3px rgba(140,255,107,.08)}
button{width:100%;margin-top:18px;padding:13px;border:0;border-radius:12px;background:linear-gradient(180deg,#1f3a28,#182c20);color:#dfffe0;font-size:15px;font-weight:600;cursor:pointer;border:1px solid rgba(140,255,107,.35)}
.err{color:var(--danger);font-size:13px;min-height:18px;text-align:center;margin-top:10px}
</style></head><body>
<div class="box">
  <div class="logo">W3</div>
  <h1>XiaoZhi Web3 Vault</h1>
  <p>Enter PIN to login<br>PIN shown on device boot for 30s, or check serial log</p>
  <label for="pin">PIN (6 digits)</label>
  <input id="pin" type="password" inputmode="numeric" maxlength="6" placeholder="••••••" autofocus>
  <div class="err" id="err"></div>
  <button onclick="login()" id="loginBtn">Login</button>
</div>
<script>
const L = {zh:{title:'小智 Web3 Vault · 登录',h1:'小智 Web3 Vault',p:'输入配对码登录<br>配对码在设备开机时显示 30 秒，或从串口日志查看',label:'配对码（6 位数字）',placeholder:'••••••',btn:'登录',err_pin:'请输入 6 位数字配对码',err_login:'登录失败',err_conn:'连接失败：'},
       en:{title:'XiaoZhi Web3 Vault · Login',h1:'XiaoZhi Web3 Vault',p:'Enter PIN to login<br>PIN shown on device boot for 30s, or check serial log',label:'PIN (6 digits)',placeholder:'••••••',btn:'Login',err_pin:'Please enter 6-digit PIN',err_login:'Login failed',err_conn:'Connection failed: '}};
function t(key){ return L[localStorage.getItem('lang')||'zh'][key]; }
function applyLang(){
  document.title = t('title');
  document.querySelector('h1').textContent = t('h1');
  document.querySelector('p').innerHTML = t('p');
  document.querySelector('label[for=pin]').textContent = t('label');
  document.getElementById('pin').placeholder = t('placeholder');
  document.getElementById('loginBtn').textContent = t('btn');
}
async function login(){
  const pin=document.getElementById('pin').value.trim();
  const err=document.getElementById('err');
  if(!/^\d{6}$/.test(pin)){err.textContent=t('err_pin');return;}
  try{
    const r=await fetch('/api/login',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({pin})});
    const d=await r.json();
    if(r.ok&&d.ok){location.href='/';}else{err.textContent=d.error||t('err_login');}
  }catch(e){err.textContent=t('err_conn')+e.message;}
}
document.getElementById('pin').addEventListener('keydown',e=>{if(e.key==='Enter')login();});
applyLang();
</script></body></html>)HTML";const char kPage[] = R"HTML(<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>XiaoZhi Web3 Vault</title>
<style>
:root{
  --bg:#0a0d10;--bg2:#12171c;--card:#141a20;--card2:#101519;
  --line:#26303a;--line2:#1d252d;--text:#e8efe8;--muted:#8a9690;
  --accent:#8cff6b;--accent2:#49dcb1;--warn:#ffbf5f;--danger:#ff6f6a;
  --radius:16px;--mono:ui-monospace,"SFMono-Regular",Menlo,Consolas,monospace;
  --sans:"Avenir Next","PingFang SC","HarmonyOS Sans SC","Noto Sans SC","Segoe UI",sans-serif;
}
*{box-sizing:border-box}
body{margin:0;color:var(--text);font-family:var(--sans);background:
  radial-gradient(1200px 500px at 10% -10%,rgba(140,255,107,.12),transparent 60%),
  radial-gradient(800px 400px at 100% 0%,rgba(73,220,177,.10),transparent 55%),
  linear-gradient(180deg,#0a0d10,#0b1014 40%,#090c0f);
  min-height:100vh}
.wrap{max-width:1100px;margin:0 auto;padding:20px 16px 40px}
.top{display:flex;gap:16px;justify-content:space-between;align-items:flex-start;margin-bottom:18px}
.brand{display:flex;gap:14px;align-items:center}
.logo{width:44px;height:44px;border-radius:14px;background:linear-gradient(135deg,rgba(140,255,107,.22),rgba(73,220,177,.08));
  border:1px solid rgba(140,255,107,.35);display:grid;place-items:center;color:var(--accent);font-weight:700;font-family:var(--mono);box-shadow:0 0 0 1px rgba(140,255,107,.06),0 12px 30px rgba(0,0,0,.35)}
h1{margin:0;font-size:28px;letter-spacing:.02em;line-height:1.1}
.sub{color:var(--muted);font-size:13px;margin-top:5px}
.badges{display:flex;gap:8px;flex-wrap:wrap;justify-content:flex-end}
.pill{padding:7px 12px;border-radius:999px;border:1px solid var(--line);background:rgba(255,255,255,.03);font-size:12px;color:var(--muted)}
.pill.live{color:var(--accent);border-color:rgba(140,255,107,.28);background:rgba(140,255,107,.07)}
.pill.live::before{content:"";display:inline-block;width:7px;height:7px;border-radius:50%;background:var(--accent);margin-right:7px;vertical-align:middle;box-shadow:0 0 12px rgba(140,255,107,.9)}
.stats{display:grid;grid-template-columns:repeat(4,1fr);gap:12px;margin:18px 0 22px}
.stat{background:linear-gradient(180deg,rgba(255,255,255,.03),rgba(255,255,255,.015));border:1px solid var(--line);border-radius:14px;padding:14px 16px}
.stat .k{font-size:12px;color:var(--muted);margin-bottom:8px}
.stat .v{font-size:24px;font-weight:650;letter-spacing:.01em}
.stat .v small{font-size:13px;color:var(--muted);font-weight:500;margin-left:4px}
.grid{display:grid;grid-template-columns:1.2fr .8fr;gap:16px}
.panel{background:linear-gradient(180deg,rgba(255,255,255,.025),rgba(255,255,255,.01));border:1px solid var(--line);border-radius:var(--radius);padding:18px;margin-bottom:16px;backdrop-filter:blur(6px)}
.ph{display:flex;justify-content:space-between;align-items:center;gap:12px;margin-bottom:14px}
.ph h2{margin:0;font-size:14px;letter-spacing:.08em;text-transform:uppercase;color:#cfd8d2}
.ph .hint{font-size:12px;color:var(--muted)}
.card{background:var(--card2);border:1px solid var(--line2);border-radius:14px;padding:14px;margin-bottom:10px}
.row{display:flex;justify-content:space-between;gap:12px;align-items:flex-start}
.alias{font-weight:650;font-size:15px}
.addr{font-family:var(--mono);font-size:12px;color:#9aa6a0;word-break:break-all;margin-top:8px;line-height:1.6}
.bal{font-family:var(--mono);font-size:24px;margin-top:10px;color:#f3f7f4}
.bal.empty{color:#66726c;font-size:16px}
.chain{display:inline-flex;align-items:center;padding:4px 9px;border-radius:999px;font-size:11px;font-weight:700;letter-spacing:.04em;
  color:var(--accent2);background:rgba(73,220,177,.08);border:1px solid rgba(73,220,177,.2);margin-left:8px;vertical-align:middle}
.chain.btc{color:#f6c35c;background:rgba(246,195,92,.08);border-color:rgba(246,195,92,.2)}
.meta{font-size:12px;color:var(--muted);line-height:1.7}
label{display:block;font-size:12px;color:#b8c3bd;margin:10px 0 6px}
input,select{width:100%;background:#0d1216;color:var(--text);border:1px solid #2a343d;border-radius:12px;padding:12px 13px;font-size:14px;outline:none;transition:border .15s,box-shadow .15s}
input:focus,select:focus{border-color:rgba(140,255,107,.55);box-shadow:0 0 0 3px rgba(140,255,107,.08)}
input::placeholder{color:#5f6b66}
.grid2{display:grid;grid-template-columns:1fr 1fr;gap:10px}
.actions{display:flex;gap:10px;flex-wrap:wrap;margin-top:12px}
button{appearance:none;border:1px solid #34404a;background:#182028;color:var(--text);padding:10px 14px;border-radius:12px;font-size:13px;font-weight:600;cursor:pointer}
button:hover{border-color:#4a5864}
button.primary{background:linear-gradient(180deg,#1f3a28,#182c20);border-color:rgba(140,255,107,.35);color:#dfffe0}
button.ghost{background:transparent}
button.danger{background:transparent;border-color:rgba(255,111,106,.25);color:#ffb0ad}
button.on{background:rgba(140,255,107,.1);border-color:rgba(140,255,107,.35);color:var(--accent)}
.chips{display:flex;flex-wrap:wrap;gap:8px;margin-top:10px}
.chip{display:inline-flex;align-items:center;gap:8px;padding:6px 10px;border-radius:999px;background:#151c22;border:1px solid #2a333c;font-size:12px;color:#cfd8d2}
.chip a{color:#8a9690;text-decoration:none;font-size:13px}
.chip a:hover{color:var(--danger)}
.news{padding:12px 0;border-bottom:1px solid #1e262c;font-size:13px;line-height:1.75}
.news:last-child{border-bottom:0;padding-bottom:0}
.src{display:inline-block;font-size:11px;color:var(--accent2);margin-right:8px;font-weight:700}
.err{min-height:20px;margin:0 0 10px;color:var(--danger);font-size:13px}
.warn{color:var(--warn);font-size:12px}
.check{display:flex;gap:10px;align-items:flex-start;margin:10px 0;color:#d7e0da;font-size:14px}
.check input{width:auto;margin-top:2px;accent-color:#8cff6b}
.radio-group{display:flex;gap:16px;flex-wrap:wrap;margin:10px 0}
.radio{display:flex;gap:8px;align-items:center;cursor:pointer;font-size:14px;color:#d7e0da}
.radio input{width:auto;accent-color:#8cff6b;transform:scale(1.15)}
.divider{height:1px;background:var(--line2);margin:14px 0}
.empty{color:var(--muted);font-size:13px;padding:8px 0}
.foot{margin-top:10px;color:#6f7a75;font-size:12px}
@media (max-width:900px){.grid{grid-template-columns:1fr}.stats{grid-template-columns:repeat(2,1fr)}}
@media (max-width:560px){.top{flex-direction:column}.stats{grid-template-columns:1fr 1fr}.grid2{grid-template-columns:1fr}h1{font-size:24px}.bal{font-size:20px}}
</style></head><body>
<div class="wrap">
  <div class="top">
    <div class="brand">
      <div class="logo">W3</div>
      <div>
        <h1 id="title">XiaoZhi Web3 Vault</h1>
        <div class="sub" id="sub">Local watch-only console · Private keys never on device · AI reads only aliases &amp; balances</div>
      </div>
    </div>
    <div class="badges">
      <div class="pill live">LOCAL ONLY</div>
      <div class="pill" id="netstate">LAN :8080</div>
      <button class="ghost" onclick="post('/api/refresh',{}).then(()=>tip(t('tip_refresh')))">Refresh</button>
    </div>
  </div>
  <div class="err" id="err"></div>
  <div class="stats">
    <div class="stat"><div class="k" id="k_wallets">Wallets</div><div class="v" id="sw">0</div></div>
    <div class="stat"><div class="k" id="k_chains">Enabled Chains</div><div class="v" id="sr">0</div></div>
    <div class="stat"><div class="k" id="k_fiat">Fiat</div><div class="v" id="sf">USD</div></div>
    <div class="stat"><div class="k" id="k_news">News Broadcast</div><div class="v" id="sn">Off</div></div>
  </div>

  <div class="grid">
    <div>
      <div class="panel">
        <div class="ph"><h2 id="h_wallets">Wallets</h2><div class="hint" id="hint_wallets">Only register public addresses</div></div>
        <div id="wallets"></div>
        <div class="divider"></div>
        <label id="lbl_alias">Alias</label>
        <input id="alias" placeholder="e.g. Main Wallet">
        <label id="lbl_addr">Address</label>
        <input id="addr" placeholder="BTC / EVM Address" autocapitalize="off" spellcheck="false">
        <div class="actions"><button class="primary" onclick="addWallet()">Add Wallet</button></div>
      </div>

      <div class="panel">
        <div class="ph"><h2 id="h_chains">Chains &amp; Tokens</h2><div class="hint" id="hint_chains">Custom RPC, key stored only on device</div></div>
        <div id="rpcs"></div>
        <div class="divider"></div>
        <div class="meta" id="meta_rpc">Add RPC (URL supports <span style="font-family:var(--mono);color:#cfd8d2">{key}</span> placeholder)</div>
        <label id="lbl_rname">Name</label><input id="rname" placeholder="e.g. Alchemy Base">
        <label id="lbl_rurl">RPC URL</label><input id="rurl" placeholder="https://.../{key}" autocapitalize="off" spellcheck="false">
        <div class="grid2">
          <div><label id="lbl_rkey">API Key (optional)</label><input id="rkey" placeholder="Not echoed back" autocapitalize="off" spellcheck="false"></div>
          <div><label id="lbl_rsym">Native Symbol (optional)</label><input id="rsym" placeholder="Auto-detect"></div>
        </div>
        <div class="actions"><button class="primary" onclick="addRpc()">Add RPC</button></div>
        <div class="divider"></div>
        <div class="meta" id="meta_token">Custom Tokens (symbol/decimals auto-fetched if empty)</div>
        <label id="lbl_chain">Chain</label><select id="trpc"></select>
        <label id="lbl_taddr">Contract Address</label><input id="taddr" placeholder="0x..." autocapitalize="off" spellcheck="false">
        <div class="grid2">
          <div><label id="lbl_tsym">Symbol (optional)</label><input id="tsym" placeholder="USDC"></div>
          <div><label id="lbl_tdec">Decimals (optional)</label><input id="tdec" placeholder="18" inputmode="numeric"></div>
        </div>
        <div class="divider"></div>
        <div class="meta" id="meta_icon">Upload Token Icon (PNG, ≤50KB, auto key=lowercase symbol)</div>
        <label id="lbl_ikey">Icon Key (lowercase, e.g. usdc)</label><input id="ikey" placeholder="usdc">
        <label id="lbl_icon_file">Icon File (PNG, ≤50KB, optional)</label>
        <input type="file" id="iconFile" accept="image/png" onchange="handleIconFile(this)">
        <div id="iconPreview" style="display:none; margin-top:8px;">
          <img id="previewImg" width="64" height="64" style="border-radius:8px;border:1px solid var(--line)">
          <canvas id="cropCanvas" width="48" height="48" style="display:none"></canvas>
          <div class="actions" style="margin-top:8px;">
            <button onclick="uploadIcon()">Upload &amp; Override</button>
            <button class="ghost" onclick="clearIconPreview()">Cancel</button>
          </div>
        </div>
        <div class="actions"><button onclick="addToken()">Add Token</button><button class="danger" onclick="deleteIcon()">Delete Icon</button></div>
      </div>
    </div>

    <div>
      <div class="panel">
        <div class="ph"><h2 id="h_news">News Broadcast</h2><div class="hint" id="hint_news">Edge TTS · No API key needed</div></div>
        <div class="meta" id="meta_news">Device speaks only when idle, never interrupts conversations. Realtime=speak on new flash; Digest=summarize by interval.</div>
        <div class="radio-group">
          <label class="radio"><input type="radio" name="news_mode" id="nrt" value="realtime"><span id="rb_realtime">Realtime</span></label>
          <label class="radio"><input type="radio" name="news_mode" id="ndg" value="digest"><span id="rb_digest">Digest</span></label>
          <label class="radio"><input type="radio" name="news_mode" id="noff" value="off"><span id="rb_off">Off</span></label>
        </div>
        <div id="realtime_settings" style="margin-left: 24px;">
          <label id="lbl_npoll">Poll Interval (sec, default 120)</label>
          <input id="npoll" inputmode="numeric" placeholder="120">
        </div>
        <div id="digest_settings" style="margin-left: 24px;">
          <label id="lbl_ndmin">Digest Interval (min, default 60)</label>
          <input id="ndmin" inputmode="numeric" placeholder="60">
        </div>
        <label id="lbl_nvoice">Voice (Edge voice)</label>
        <input id="nvoice" placeholder="zh-CN-XiaoxiaoNeural">
        <label id="lbl_nspeed">Speed (-50 to 50, default 0)</label>
        <input id="nspeed" inputmode="numeric" placeholder="0">
        <div class="actions"><button class="primary" onclick="saveNewsCfg()">Save Broadcast Settings</button></div>
        <div class="divider"></div>
        <div class="meta" id="meta_tts">Test TTS</div>
        <label id="lbl_tts_text">Test Text</label>
        <input id="tts_test_text" placeholder="Enter text to speak" value="Hello, this is a test broadcast">
        <div class="actions"><button class="primary" onclick="testTts()">Test Broadcast</button></div>
      </div>

      <div class="panel">
        <div class="ph"><h2 id="h_settings">Settings</h2><div class="hint" id="hint_settings">Stored on device</div></div>
        <label id="lbl_fiat">Fiat</label>
        <select id="fiat" onchange="setFiat(this.value)">
          <option value="usd">USD (US Dollar)</option>
          <option value="cny">CNY (Chinese Yuan)</option>
          <option value="eur">EUR (Euro)</option>
        </select>
        <div class="divider"></div>
        <label id="lbl_price_source">Price Source</label>
        <div class="meta" id="meta_price">Switched to on-chain oracle (Chainlink, Ethereum mainnet). Price &amp; 24h change fetched via RPC from oracle, 7-day history stored locally.</div>
        <div class="divider"></div>
        <label id="lbl_scrpg">Screen Page Interval (sec, default 5)</label>
        <input id="scrpg" inputmode="numeric" placeholder="5">
        <div class="meta" id="meta_scrpg">Holdings/address pages auto-rotate; loops back to first page.</div>
        <label id="lbl_colors">Price Color (24h% on holdings page)</label>
        <div class="radio-group">
          <label class="radio"><input type="radio" name="color_mode" id="c_cn" value="cn"><span id="rb_cn">Red Up Green Down (CN)</span></label>
          <label class="radio"><input type="radio" name="color_mode" id="c_us" value="us"><span id="rb_us">Green Up Red Down (US)</span></label>
        </div>
        <div class="actions"><button onclick="saveScreenCfg()">Save Screen Settings</button><button class="primary" onclick="saveColors()">Save Colors</button></div>
        <div class="divider"></div>
        <label id="lbl_lang">Language / Language</label>
        <select id="lang" onchange="setLang(this.value)">
          <option value="zh">中文</option>
          <option value="en">English</option>
        </select>
        <div class="divider"></div>
        <label id="lbl_pin">Admin PIN (6 digits)</label>
        <input id="pin" placeholder="Enter new 6-digit PIN" inputmode="numeric" maxlength="6">
        <div class="meta warn" id="meta_pin">PIN changed → screen no longer shows PIN; forgot? Check serial log.</div>
        <div class="actions"><button class="danger" onclick="setPin()">Change PIN</button></div>
      </div>

      <div class="panel">
        <div class="ph"><h2 id="h_news_list">News</h2><div class="hint" id="hint_news_list">Jinse Finance / Odaily</div></div>
        <div id="news"></div>
      </div>
    </div>
  </div>
  <div class="foot" id="foot">Web3 Vault runs locally. External news/market/RPC data used for display &amp; broadcast only, never enters AI control chain.</div>
</div>
<script>
const el = id => document.getElementById(id);
const esc = s => String(s).replace(/[&<>"']/g, c =>
  ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
function tip(t){ el('err').textContent = t; el('err').style.color = '#8cff6b'; }
function fail(e){ el('err').textContent = (e && e.error) || e || 'Error'; el('err').style.color = '#ff6f6a'; }
let state = null;

const L = {
  zh: {
    title: "小智 Web3 Vault",
    sub: "本地 watch-only 控制台 · 私钥不入设备 · AI 只读别名与余额",
    netstate: "LAN :8080",
    k_wallets: "钱包数量", k_chains: "已启用链", k_fiat: "法币单位", k_news: "新闻播报",
    h_wallets: "钱包", hint_wallets: "只登记公开地址",
    lbl_alias: "别名", lbl_addr: "地址", btn_add_wallet: "添加钱包",
    h_chains: "链与代币", hint_chains: "RPC 自定义，key 仅本机保存",
    meta_rpc: '添加 RPC（URL 支持 <span style="font-family:var(--mono);color:#cfd8d2">{key}</span> 占位）',
    lbl_rname: "名称", lbl_rurl: "RPC URL", lbl_rkey: "API Key（可留空）", lbl_rsym: "原生币符号（可留空）",
    btn_add_rpc: "添加 RPC",
    meta_token: "自定义代币（符号/精度留空可链上读取）",
    lbl_chain: "链", lbl_taddr: "合约地址", lbl_tsym: "符号（可留空）", lbl_tdec: "精度（可留空）",
    meta_icon: "上传代币图标（PNG，≤50KB，自动按 key=小写符号存储）",
    lbl_ikey: "图标 Key（小写符号，如 usdc）",
    lbl_icon_file: "图标文件 (PNG, ≤50KB，可选)",
    btn_upload_icon: "上传并覆盖", btn_cancel_icon: "取消",
    btn_add_token: "添加代币", btn_del_icon: "删除图标",
    h_news: "新闻语音播报", hint_news: "Edge TTS · 无密钥",
    meta_news: "设备空闲时才朗读，不打断对话。实时=发现新快讯就读；定时=按间隔汇总读。",
    rb_realtime: "实时播报", rb_digest: "定时汇总", rb_off: "关闭",
    lbl_npoll: "实时轮询间隔（秒，默认 120）",
    lbl_ndmin: "汇总间隔（分钟，默认 60）",
    lbl_nvoice: "音色（Edge voice）", lbl_nspeed: "语速（-50 到 50，默认 0）",
    btn_save_news: "保存播报设置",
    meta_tts: "测试语音播报", lbl_tts_text: "测试文本", btn_test_tts: "测试播报",
    h_settings: "设置", hint_settings: "本机保存",
    lbl_fiat: "法币单位", lbl_price_source: "行情源",
    meta_price: "已切换为链上预言机（Chainlink，Ethereum mainnet）。价格与 24h 涨跌由设备通过 RPC 读取预言机并本地计算（保存 7 天历史）。",
    lbl_scrpg: "屏幕翻页间隔（秒，默认 5）",
    meta_scrpg: "持仓/地址页自动翻页；翻到最后会回到第一页。",
    lbl_colors: "涨跌颜色（持仓页 24h%）",
    rb_cn: "红涨绿跌 (CN)", rb_us: "绿涨红跌 (国际)",
    btn_save_screen: "保存屏幕设置", btn_save_colors: "保存颜色",
    lbl_lang: "语言 / Language",
    lbl_pin: "管理页配对码（6 位数字）", meta_pin: "改码后屏幕不再显示配对码；若忘记可从串口日志找回。",
    btn_set_pin: "修改配对码",
    h_news_list: "快讯", hint_news_list: "金色财经 / Odaily",
    foot: "Web3 Vault 运行在设备本地。外部新闻/行情/RPC 数据仅用于展示与播报，不进入 AI 控制链。",
    empty_wallets: "还没有钱包。添加公开地址后，设备会定时刷新余额（不保存私钥）。",
    empty_rpcs: "没有 RPC，EVM 余额无法查询。",
    empty_news: "暂无快讯，首次抓取完成后会显示。",
    err_alias_addr: "别名和地址都要填", tip_wallet_added: "钱包已添加",
    err_rpc_params: "参数缺失", tip_rpc_added: "RPC 已添加",
    tip_refresh: "已请求刷新，几秒后更新",
    err_token_params: "参数缺失", tip_token_added: "代币已添加",
    err_icon_key_b64: "key 和 base64 数据都要填", tip_icon_uploaded: "图标已上传",
    err_icon_key: "请填 key", tip_icon_deleted: "图标已删除",
    tip_fiat_updated: "法币单位已更新",
    tip_price_source: "已使用链上预言机，无需配置",
    tip_screen_saved: "屏幕翻页间隔已保存",
    tip_colors_saved: "涨跌颜色已保存，刷新持仓页生效",
    tip_lang_zh: "语言已切换为中文", tip_lang_en: "Language switched to English",
    err_pin_format: "配对码必须是 6 位数字", tip_pin_changed: "配对码已修改，请用新配对码重新登录（用户名 web3）",
    tip_news_saved: "播报设置已保存",
    err_both_fields: "请输入测试文本", tip_tts_sent: "播报请求已发送",
    tip_refresh_req: "已请求刷新，几秒后更新",
    empty_no_wallets: "还没有钱包。添加公开地址后，设备会定时刷新余额（不保存私钥）。",
    empty_no_rpcs: "没有 RPC，EVM 余额无法查询。",
    empty_no_news: "暂无快讯，首次抓取完成后会显示。",
    chip_no_price: "无价"
  },
  en: {
    title: "XiaoZhi Web3 Vault",
    sub: "Local watch-only console · Private keys never on device · AI reads only aliases &amp; balances",
    netstate: "LAN :8080",
    k_wallets: "Wallets", k_chains: "Enabled Chains", k_fiat: "Fiat", k_news: "News Broadcast",
    h_wallets: "Wallets", hint_wallets: "Only register public addresses",
    lbl_alias: "Alias", lbl_addr: "Address", btn_add_wallet: "Add Wallet",
    h_chains: "Chains &amp; Tokens", hint_chains: "Custom RPC, key stored only on device",
    meta_rpc: 'Add RPC (URL supports <span style="font-family:var(--mono);color:#cfd8d2">{key}</span> placeholder)',
    lbl_rname: "Name", lbl_rurl: "RPC URL", lbl_rkey: "API Key (optional)", lbl_rsym: "Native Symbol (optional)",
    btn_add_rpc: "Add RPC",
    meta_token: "Custom Tokens (symbol/decimals auto-fetched if empty)",
    lbl_chain: "Chain", lbl_taddr: "Contract Address", lbl_tsym: "Symbol (optional)", lbl_tdec: "Decimals (optional)",
    meta_icon: "Upload Token Icon (PNG, ≤50KB, auto key=lowercase symbol)",
    lbl_ikey: "Icon Key (lowercase, e.g. usdc)",
    lbl_icon_file: "Icon File (PNG, ≤50KB, optional)",
    btn_upload_icon: "Upload &amp; Override", btn_cancel_icon: "Cancel",
    btn_add_token: "Add Token", btn_del_icon: "Delete Icon",
    h_news: "News Broadcast", hint_news: "Edge TTS · No API key needed",
    meta_news: "Device speaks only when idle, never interrupts conversations. Realtime=speak on new flash; Digest=summarize by interval.",
    rb_realtime: "Realtime", rb_digest: "Digest", rb_off: "Off",
    lbl_npoll: "Poll Interval (sec, default 120)",
    lbl_ndmin: "Digest Interval (min, default 60)",
    lbl_nvoice: "Voice (Edge voice)", lbl_nspeed: "Speed (-50 to 50, default 0)",
    btn_save_news: "Save Broadcast Settings",
    meta_tts: "Test TTS", lbl_tts_text: "Test Text", btn_test_tts: "Test TTS",
    h_settings: "Settings", hint_settings: "Stored on device",
    lbl_fiat: "Fiat", lbl_price_source: "Price Source",
    meta_price: "Switched to on-chain oracle (Chainlink, Ethereum mainnet). Price &amp; 24h change fetched via RPC from oracle, 7-day history stored locally.",
    lbl_scrpg: "Screen Page Interval (sec, default 5)",
    meta_scrpg: "Holdings/address pages auto-rotate; loops back to first page.",
    lbl_colors: "Price Color (24h% on holdings page)",
    rb_cn: "Red Up Green Down (CN)", rb_us: "Green Up Red Down (US)",
    btn_save_screen: "Save Screen Settings", btn_save_colors: "Save Colors",
    lbl_lang: "Language / Language",
    lbl_pin: "Admin PIN (6 digits)", meta_pin: "PIN changed → screen no longer shows PIN; forgot? Check serial log.",
    btn_set_pin: "Change PIN",
    h_news_list: "News", hint_news_list: "Jinse Finance / Odaily",
    foot: "Web3 Vault runs locally. External news/market/RPC data used for display &amp; broadcast only, never enters AI control chain.",
    empty_wallets: "No wallets yet. Add public addresses to start periodic balance refresh (no private keys stored).",
    empty_rpcs: "No RPCs, EVM balances unavailable.",
    empty_news: "No news yet, will appear after first fetch.",
    err_alias_addr: "Alias and address are required", tip_wallet_added: "Wallet added",
    err_rpc_params: "Missing parameters", tip_rpc_added: "RPC added",
    tip_refresh: "Refresh requested, updating in a few seconds",
    err_token_params: "Missing parameters", tip_token_added: "Token added",
    err_icon_key_b64: "Key and base64 data required", tip_icon_uploaded: "Icon uploaded",
    err_icon_key: "Please provide key", tip_icon_deleted: "Icon deleted",
    tip_fiat_updated: "Fiat unit updated",
    tip_price_source: "Using on-chain oracle, no config needed",
    tip_screen_saved: "Screen page interval saved",
    tip_colors_saved: "Price colors saved, refresh holdings page to apply",
    tip_lang_zh: "语言已切换为中文", tip_lang_en: "Language switched to English",
    err_pin_format: "PIN must be 6 digits", tip_pin_changed: "PIN changed, please login with new PIN (user: web3)",
    tip_news_saved: "Broadcast settings saved",
    err_both_fields: "Please enter test text", tip_tts_sent: "Broadcast request sent",
    tip_refresh_req: "Refresh requested, updating in a few seconds",
    empty_no_wallets: "No wallets yet. Add public addresses to start periodic balance refresh (no private keys stored).",
    empty_no_rpcs: "No RPCs, EVM balances unavailable.",
    empty_no_news: "No news yet, will appear after first fetch.",
    chip_no_price: "No Price"
  }
};

function t(key) {
  const lang = localStorage.getItem('lang') || 'zh';
  return L[lang][key] || key;
}

function applyLang() {
  // Static elements with id
  document.title = L[localStorage.getItem('lang') || 'zh'].title;
  const ids = ['title','sub','netstate','k_wallets','k_chains','k_fiat','k_news',
    'h_wallets','hint_wallets','lbl_alias','lbl_addr','btn_add_wallet',
    'h_chains','hint_chains','meta_rpc','lbl_rname','lbl_rurl','lbl_rkey','lbl_rsym','btn_add_rpc',
    'meta_token','lbl_chain','lbl_taddr','lbl_tsym','lbl_tdec',
    'meta_icon','lbl_ikey','lbl_icon_file','btn_upload_icon','btn_cancel_icon',
    'btn_add_token','btn_del_icon',
    'h_news','hint_news','meta_news','rb_realtime','rb_digest','rb_off',
    'lbl_npoll','lbl_ndmin','lbl_nvoice','lbl_nspeed','btn_save_news',
    'meta_tts','lbl_tts_text','btn_test_tts',
    'h_settings','hint_settings','lbl_fiat','lbl_price_source','meta_price',
    'lbl_scrpg','meta_scrpg','lbl_colors','rb_cn','rb_us',
    'btn_save_screen','btn_save_colors','lbl_lang','lbl_pin','meta_pin','btn_set_pin',
    'h_news_list','hint_news_list','foot',
    'empty_wallets','empty_rpcs','empty_news',
    'chip_no_price'];
  ids.forEach(id => {
    const el = document.getElementById(id);
    if (el) {
      if (el.tagName === 'INPUT' || el.tagName === 'TEXTAREA') {
        el.placeholder = t(id);
      } else if (el.tagName === 'SELECT') {
        // options handled separately
      } else {
        el.innerHTML = t(id);
      }
    }
  });
  // Radio buttons
  ['rb_realtime','rb_digest','rb_off','rb_cn','rb_us'].forEach(id => {
    const el = document.getElementById(id);
    if (el) el.textContent = t(id);
  });
  // Select options (fiat)
  const fiatSel = document.getElementById('fiat');
  if (fiatSel) {
    const opts = fiatSel.querySelectorAll('option');
    const labels = {usd: t('fiat_usd')||'USD', cny: t('fiat_cny')||'CNY', eur: t('fiat_eur')||'EUR'};
    // We'll handle fiat labels via the select's onchange or just leave as-is since they're clear
  }
  // Update dynamic placeholders
  ['alias','addr','rname','rurl','rkey','rsym','taddr','tsym','tdec','ikey','npoll','ndmin','nvoice','nspeed','tts_test_text','scrpg','pin'].forEach(id => {
    const el = document.getElementById(id);
    if (el) el.placeholder = t(id);
  });
  // Update select options texts
  const langSel = document.getElementById('lang');
  if (langSel) {
    langSel.querySelector('option[value=zh]').textContent = '中文';
    langSel.querySelector('option[value=en]').textContent = 'English';
  }
  const colorSel = document.querySelectorAll('input[name=color_mode] + span');
  colorSel.forEach((span, i) => {
    const val = span.previousElementSibling.value;
    if (val === 'cn') span.textContent = t('rb_cn');
    else if (val === 'us') span.textContent = t('rb_us');
  });
  const newsModeSpans = document.querySelectorAll('input[name=news_mode] + span');
  newsModeSpans.forEach((span, i) => {
    const val = span.previousElementSibling.value;
    if (val === 'realtime') span.textContent = t('rb_realtime');
    else if (val === 'digest') span.textContent = t('rb_digest');
    else if (val === 'off') span.textContent = t('rb_off');
  });
}

function setLang(lang) {
  post('/api/lang', {lang}).then(ok => {
    if (ok) {
      localStorage.setItem('lang', lang);
      tip(lang === 'zh' ? '语言已切换为中文' : 'Language switched to English');
      applyLang();
      // Also reload to refresh dynamic content from server
      setTimeout(() => location.reload(), 300);
    }
  });
}

// Icon file handling
function handleIconFile(input) {
  const file = input.files[0];
  if (!file || file.type !== 'image/png') { fail(t('err_icon_type') || 'Please select a PNG file'); return; }
  if (file.size > 50 * 1024) { fail(t('err_icon_size') || 'File must be ≤50KB'); return; }
  const img = document.getElementById('previewImg');
  img.onload = () => {
    const canvas = document.getElementById('cropCanvas');
    const ctx = canvas.getContext('2d');
    const size = Math.min(img.width, img.height);
    const sx = (img.width - size) / 2;
    const sy = (img.height - size) / 2;
    ctx.drawImage(img, sx, sy, size, size, 0, 0, 48, 48);
    img.src = canvas.toDataURL('image/png');
    document.getElementById('iconPreview').style.display = 'block';
  };
  img.src = URL.createObjectURL(file);
}

function clearIconPreview() {
  document.getElementById('iconPreview').style.display = 'none';
  document.getElementById('iconFile').value = '';
  document.getElementById('previewImg').src = '';
}

async function uploadIcon() {
  const key = document.getElementById('ikey').value.trim().toLowerCase();
  const fileInput = document.getElementById('iconFile');
  if (!key) { fail(t('err_icon_key') || 'Please provide key'); return; }
  if (!fileInput.files[0]) { fail(t('err_icon_file') || 'Please select a file'); return; }
  const canvas = document.getElementById('cropCanvas');
  const blob = await new Promise(r => canvas.toBlob(r, 'image/png'));
  const formData = new FormData();
  formData.append('key', key);
  formData.append('icon', blob, 'icon.png');
  const r = await fetch('/api/icon/upload', {method:'POST', body: formData});
  const d = await r.json();
  if (d.ok) {
    document.getElementById('iconPreview').style.display = 'none';
    fileInput.value = '';
    document.getElementById('previewImg').src = '';
    tip(t('tip_icon_uploaded') || 'Icon uploaded');
  } else {
    fail(d.error);
  }
}

function deleteIcon() {
  const key = document.getElementById('ikey').value.trim().toLowerCase();
  if (!key) { fail(t('err_icon_key') || 'Please provide key'); return; }
  if (!confirm('Delete icon ' + key + '?')) return;
  post('/api/icon/delete', {key}).then(ok => {
    if (ok) tip(t('tip_icon_deleted') || 'Icon deleted');
  });
}

// Override post for multipart uploads (only for icon upload)
async function post(url, body, isFormData = false) {
  if (isFormData) {
    const r = await fetch(url, {method:'POST', body: body});
    if (r.status === 401) { location.href='/'; return false; }
    const d = await r.json();
    if (!d.ok) { fail(d.error); return false; }
    return true;
  }
  // Original JSON post
  document.getElementById('err').textContent = '';
  try {
    const r = await fetch(url, {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify(body)});
    if (r.status === 401) { location.href='/'; return false; }
    const d = await r.json();
    if (!d.ok) { fail(d.error); return false; }
    await load();
    return true;
  } catch (e) { fail('Connection failed: ' + e.message); return false; }
}

function addWallet() {
  const alias = document.getElementById('alias').value.trim(), addr = document.getElementById('addr').value.trim();
  if (!alias || !addr) { fail(t('err_alias_addr') || 'Alias and address are required'); return; }
  post('/api/wallets', {alias, addr}).then(ok => { if (ok) { document.getElementById('alias').value=''; document.getElementById('addr').value=''; tip(t('tip_wallet_added') || 'Wallet added'); } });
}

function addRpc() {
  post('/api/rpc', {name: document.getElementById('rname').value.trim(), url: document.getElementById('rurl').value.trim(),
    key: document.getElementById('rkey').value.trim(), symbol: document.getElementById('rsym').value.trim()}).then(ok => {
  if (ok) { document.getElementById('rname').value=''; document.getElementById('rurl').value=''; document.getElementById('rkey').value=''; document.getElementById('rsym').value=''; tip(t('tip_rpc_added') || 'RPC added'); }
});
}

function addToken() {
  post('/api/token', {rpc: document.getElementById('trpc').value, addr: document.getElementById('taddr').value.trim(),
    symbol: document.getElementById('tsym').value.trim(), decimals: document.getElementById('tdec').value.trim()}).then(ok => {
  if (ok) { document.getElementById('taddr').value=''; document.getElementById('tsym').value=''; document.getElementById('tdec').value=''; tip(t('tip_token_added') || 'Token added'); }
});
}

function setFiat(code) {
  post('/api/fiat', {fiat: code}).then(ok => { if (ok) tip(t('tip_fiat_updated') || 'Fiat updated'); else load(); });
}

function savePriceSource() {
  tip(t('tip_price_source') || 'Using on-chain oracle, no config needed');
}

function saveScreenCfg() {
  const page_sec = parseInt(document.getElementById('scrpg').value || '5', 10);
  post('/api/screen_cfg', {page_sec}).then(ok => { if (ok) tip(t('tip_screen_saved') || 'Screen page interval saved'); });
}

function saveColors() {
  const mode = document.querySelector('input[name="color_mode"]:checked')?.value || 'cn';
  post('/api/colors', {mode}).then(ok => { if (ok) tip(t('tip_colors_saved') || 'Price colors saved'); });
}

function testTts() {
  const text = document.getElementById('tts_test_text').value.trim();
  if (!text) { fail(t('err_both_fields') || 'Please enter test text'); return; }
  post('/api/tts_test', {text}).then(ok => { if (ok) tip(t('tip_tts_sent') || 'Broadcast request sent'); });
}

function setPin() {
  const pin = document.getElementById('pin').value.trim();
  if (!/^\d{6}$/.test(pin)) { fail(t('err_pin_format') || 'PIN must be 6 digits'); return; }
  post('/api/pin', {pin}).then(ok => {
    if (ok) { document.getElementById('pin').value=''; alert(t('tip_pin_changed') || 'PIN changed'); location.href='/'; }
  });
}

function saveNewsCfg() {
  const mode = document.querySelector('input[name="news_mode"]:checked')?.value || 'off';
  post('/api/news_cfg', {
    realtime_enabled: mode === 'realtime',
    digest_enabled: mode === 'digest',
    poll_sec: parseInt(document.getElementById('npoll').value || '120', 10),
    digest_min: parseInt(document.getElementById('ndmin').value || '60', 10),
    voice: document.getElementById('nvoice').value.trim() || 'zh-CN-XiaoxiaoNeural',
    speed: parseInt(document.getElementById('nspeed').value || '0', 10)
  }).then(ok => { if (ok) tip(t('tip_news_saved') || 'Broadcast settings saved'); });
}

function delWallet(addr) { if(confirm('Delete this wallet address?')) post('/api/wallets/delete', {addr}); }
function delRpc(name) { if(confirm('Delete RPC "'+name+'"? Related tokens will be removed.')) post('/api/rpc/delete', {name}); }
function toggleRpc(name, on) { post('/api/rpc/toggle', {name, enabled: on}); }
function addPreset(rpc, symbol) { post('/api/token/preset', {rpc, symbol, enabled: true}); }
function delToken(rpc, addr) { post('/api/token/delete', {rpc, addr}); }

function renderRpc(r) {
  const enabled = {};
  (r.tokens || []).forEach(t => enabled[t.symbol] = t);
  const chips = (r.tokens || []).map(tok =>
    `<span class="chip"><b>${esc(tok.symbol)}</b>${tok.has_price ? '' : '<span class="warn">'+t('chip_no_price')+'</span>'}
      <a href="#" onclick="delToken('${esc(r.name)}','${esc(tok.addr)}');return false" title="Delete">×</a></span>`).join('');
  const adds = (r.available || []).filter(a => !enabled[a.symbol]).map(a =>
    `<span class="chip"><a href="#" onclick="addPreset('${esc(r.name)}','${esc(a.symbol)}');return false">＋ ${esc(a.symbol)}</a></span>`).join('');
  return `<div class="card">
    <div class="row">
      <div>
        <div class="alias">${esc(r.name)} <span class="chain">${esc(r.symbol || 'EVM')}</span></div>
        <div class="meta" style="margin-top:8px">Chain ID ${r.chain_id} ${r.has_key ? '· <span class="warn">'+t('tip_key_saved')+'</span>' : '· '+t('tip_no_key')}</div>
      </div>
      <div class="actions" style="margin-top:0">
        <button class="${r.enabled ? 'on' : ''}" onclick="toggleRpc('${esc(r.name)}',${!r.enabled})">${r.enabled ? t('btn_enabled') : t('btn_disabled')}</button>
        <button class="danger" onclick="delRpc('${esc(r.name)}')">${t('btn_delete')}</button>
      </div>
    </div>
    <div class="addr">${esc(r.url)}</div>
    <div class="chips">${chips || ''}${adds || ''}</div>
  </div>`;
}

async function load() {
  try {
    const r = await fetch('/api/state');
    if (r.status === 401) { location.href='/'; return; }
    const d = await r.json();
    state = d;
    document.getElementById('sw').textContent = d.wallets.length;
    document.getElementById('sr').textContent = (d.evm.rpcs || []).filter(r => r.enabled).length;
    document.getElementById('sf').textContent = (d.fiat || 'usd').toUpperCase();
    const nc = d.news_cfg || {};
    document.getElementById('sn').innerHTML = (nc.realtime_enabled ? t('rb_realtime') : (nc.digest_enabled ? t('rb_digest') : t('rb_off'))) + '<small>' + (nc.realtime_enabled ? (nc.poll_sec||120)+'s' : (nc.digest_enabled ? (nc.digest_min||60)+'m' : '')) + '</small>';

    document.getElementById('wallets').innerHTML = d.wallets.length ? d.wallets.map(w =>
      `<div class="card"><div class="row"><div class="alias">${esc(w.alias)} <span class="chain ${w.chain==='BTC'?'btc':''}">${esc(w.chain)}</span></div>
       <button class="danger" onclick="delWallet('${esc(w.addr)}')">${t('btn_delete')}</button></div>
       <div class="bal ${w.balance ? '' : 'empty'}">${esc(w.balance || '待刷新')}</div>
       <div class="addr">${esc(w.addr)}</div></div>`).join('')
      : '<div class="empty">'+t('empty_no_wallets')+'</div>';

    document.getElementById('rpcs').innerHTML = d.evm.rpcs.length ? d.evm.rpcs.map(renderRpc).join('')
      : '<div class="empty">'+t('empty_no_rpcs')+'</div>';
    document.getElementById('trpc').innerHTML = d.evm.rpcs.map(r =>
      `<option value="${esc(r.name)}">${esc(r.name)}（链 ${r.chain_id}）</option>`).join('') || '<option value="">'+t('opt_add_rpc_first')+'</option>';

    document.getElementById('fiat').value = d.fiat || 'usd';
    document.getElementById('lang').value = localStorage.getItem('lang') || d.lang || 'zh';
    document.getElementById('scrpg').value = d.screen_page_sec || 5;
    const cmode = (d.up_color === 0xFF6F6A && d.down_color === 0x7CFF8A) ? 'us' : 'cn';
    document.getElementById(cmode === 'cn' ? 'c_cn' : 'c_us').checked = true;
    if (d.news_cfg) {
      document.getElementById(d.news_cfg.realtime_enabled ? 'nrt' : (d.news_cfg.digest_enabled ? 'ndg' : 'noff')).checked = true;
      document.getElementById('npoll').value = d.news_cfg.poll_sec || 120;
      document.getElementById('ndmin').value = d.news_cfg.digest_min || 60;
      document.getElementById('nvoice').value = d.news_cfg.voice || 'zh-CN-XiaoxiaoNeural';
      document.getElementById('nspeed').value = d.news_cfg.speed ?? 0;
    }
    document.getElementById('news').innerHTML = d.news.length ? d.news.map(n =>
      `<div class="news"><span class="src">${esc(n.source)}</span>${esc(n.text)}</div>`).join('')
      : '<div class="empty">'+t('empty_no_news')+'</div>';
    applyLang();
  } catch (e) { fail('Connection failed: ' + e.message); }
}

// Apply language on load
document.addEventListener('DOMContentLoaded', applyLang);
load();
</script></body></html>)HTML";

bool LoadOrCreatePin(std::string& pin) {
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    // 用户自定义配对码：长期保存，直接复用
    uint8_t custom = 0;
    bool is_custom = nvs_get_u8(handle, kNvsPinCustomKey, &custom) == ESP_OK && custom != 0;
    char buf[16] = {0};
    size_t len = sizeof(buf);
    if (is_custom && nvs_get_str(handle, kNvsPinKey, buf, &len) == ESP_OK && buf[0] != '\0') {
        pin = buf;
        nvs_close(handle);
        g_pin_visible_until_ms = 0;
        return true;
    }

    // 初始配对码：每次启动随机生成，不长期固定
    snprintf(buf, sizeof(buf), "%06u", static_cast<unsigned>(esp_random() % 1000000u));
    esp_err_t err = nvs_set_str(handle, kNvsPinKey, buf);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, kNvsPinCustomKey, 0);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        return false;
    }
    pin = buf;
    g_pin_visible_until_ms = esp_timer_get_time() / 1000 + 30 * 1000;
    return true;
}

bool IsSixDigits(const std::string& pin) {
    if (pin.size() != 6) {
        return false;
    }
    for (char c : pin) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

constexpr const char* kNvsScreenPageKey = "scr_pg";
constexpr int kDefaultScreenPageSec = 5;
constexpr const char* kNvsLangKey = "lang";
constexpr const char* kNvsUpColorKey = "col_up";
constexpr const char* kNvsDownColorKey = "col_dn";
constexpr uint32_t kDefaultUpColor = 0x7CFF8A;
constexpr uint32_t kDefaultDownColor = 0xFF6F6A;

uint32_t LoadColor(const char* key, uint32_t def) {
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) return def;
    uint32_t value = 0;
    esp_err_t err = nvs_get_u32(handle, key, &value);
    nvs_close(handle);
    return err == ESP_OK && value <= 0xFFFFFF ? value : def;
}

int LoadScreenPageSec() {
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return kDefaultScreenPageSec;
    }
    uint8_t sec = 0;
    esp_err_t err = nvs_get_u8(handle, kNvsScreenPageKey, &sec);
    nvs_close(handle);
    if (err != ESP_OK || sec < 2 || sec > 30) {
        return kDefaultScreenPageSec;
    }
    return sec;
}

std::string LoadLang() {
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return "zh";
    }
    char buf[8] = {0};
    size_t len = sizeof(buf);
    std::string lang = "zh";
    if (nvs_get_str(handle, kNvsLangKey, buf, &len) == ESP_OK && buf[0] != '\0') {
        lang = buf;
    }
    nvs_close(handle);
    return lang;
}

// 内部缓存用于 LangCode()
static std::string g_lang_cache;
static bool g_lang_loaded = false;

const char* LangCode() {
    if (!g_lang_loaded) {
        g_lang_cache = LoadLang();
        g_lang_loaded = true;
    }
    return g_lang_cache.c_str();
}

// Forward declaration
bool SaveLang(const std::string& lang);

bool SetLang(const std::string& lang, std::string& err) {
    if (lang != "zh" && lang != "en") {
        err = "语言必须是 zh 或 en";
        return false;
    }
    if (SaveLang(lang)) {
        g_lang_cache = lang;
        g_lang_loaded = true;
        return true;
    }
    err = "保存失败";
    return false;
}

bool SaveLang(const std::string& lang) {
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_str(handle, kNvsLangKey, lang.c_str());
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_OK;
}

bool BuildAuth(const std::string& pin) {
    g_expected_pin = pin;
    char tok[33] = {0};
    for (int i = 0; i < 16; i++) {
        snprintf(tok + i * 2, 3, "%02x", (unsigned)esp_random() & 0xff);
    }
    g_session_token = tok;
    return true;
}

bool Authorized(httpd_req_t* req) {
    if (g_session_token.empty()) {
        return false;
    }
    char buf[192] = {0};
    if (httpd_req_get_hdr_value_str(req, "Cookie", buf, sizeof(buf)) != ESP_OK) {
        return false;
    }
    std::string cookie(buf);
    std::string needle = "w3sess=" + g_session_token;
    if (cookie.find(needle) != std::string::npos) {
        return true;
    }
    // 也允许 Basic：密码=配对码（用户名任意），方便 curl/脚本
    char auth[96] = {0};
    if (httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) == ESP_OK) {
        std::string header(auth);
        const char* kPrefix = "Basic ";
        if (header.rfind(kPrefix, 0) == 0) {
            unsigned char decoded[96] = {0};
            size_t dlen = 0;
            std::string b64 = header.substr(strlen(kPrefix));
            if (mbedtls_base64_decode(decoded, sizeof(decoded), &dlen,
                                      reinterpret_cast<const unsigned char*>(b64.data()), b64.size()) == 0) {
                std::string raw(reinterpret_cast<char*>(decoded), dlen);
                size_t colon = raw.find(':');
                std::string pin = colon == std::string::npos ? raw : raw.substr(colon + 1);
                if (pin == g_expected_pin) return true;
            }
        }
    }
    return false;
}

esp_err_t Deny(httpd_req_t* req) {
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"未登录\"}");
}

esp_err_t SendJson(httpd_req_t* req, const std::string& json) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json.c_str(), json.size());
}

esp_err_t SendOk(httpd_req_t* req, bool ok, const std::string& error) {
    std::string json = ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"" + error + "\"}";
    return SendJson(req, json);
}

bool ReadBody(httpd_req_t* req, std::string& out) {
    if (req->content_len <= 0 || req->content_len > 1024) {
        return false;
    }
    char buf[256];
    int remaining = req->content_len;
    while (remaining > 0) {
        int n = httpd_req_recv(req, buf, std::min(static_cast<int>(sizeof(buf)), remaining));
        if (n <= 0) {
            return false;
        }
        out.append(buf, n);
        remaining -= n;
    }
    return true;
}

// 解析一个小 JSON 对象，回调里按 key 取必填/可选字符串
struct Fields {
    cJSON* root = nullptr;
    explicit Fields(const std::string& body) { root = cJSON_Parse(body.c_str()); }
    ~Fields() { cJSON_Delete(root); }
    std::string Str(const char* key, bool* found = nullptr) const {
        cJSON* item = root != nullptr ? cJSON_GetObjectItem(root, key) : nullptr;
        if (found != nullptr) {
            *found = cJSON_IsString(item);
        }
        return cJSON_IsString(item) ? item->valuestring : "";
    }
    bool Bool(const char* key, bool fallback) const {
        cJSON* item = root != nullptr ? cJSON_GetObjectItem(root, key) : nullptr;
        return cJSON_IsBool(item) ? cJSON_IsTrue(item) : fallback;
    }
};

esp_err_t HandleRoot(httpd_req_t* req) {
    if (!Authorized(req)) {
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        return httpd_resp_send(req, kLoginPage, sizeof(kLoginPage) - 1);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, kPage, sizeof(kPage) - 1);
}

esp_err_t HandleLogin(httpd_req_t* req) {
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    std::string pin = fields.Str("pin");
    if (pin != g_expected_pin) {
        return SendOk(req, false, "配对码错误");
    }
    char cookie[64];
    snprintf(cookie, sizeof(cookie), "w3sess=%s; Path=/; Max-Age=86400; HttpOnly", g_session_token.c_str());
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    return SendOk(req, true, "");
}

esp_err_t HandleState(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    auto nc = web3::GetNewsBroadcastConfig();
    char news_cfg[320];
    snprintf(news_cfg, sizeof(news_cfg),
             "{\"realtime_enabled\":%s,\"poll_sec\":%d,\"digest_enabled\":%s,\"digest_min\":%d,\"voice\":\"%s\",\"speed\":%d}",
             nc.realtime_enabled ? "true" : "false", nc.poll_sec,
             nc.digest_enabled ? "true" : "false", nc.digest_min,
             nc.voice.c_str(), nc.speed);
    std::string cg = web3::CoinGeckoBaseUrl();
    std::string cg_esc;
    for (char c : cg) {
        if (c == '\\' || c == '"') cg_esc.push_back('\\');
        cg_esc.push_back(c);
    }
    std::string lang = LoadLang();
    std::string json = "{\"wallets\":" + web3::WalletsJson() + ",\"news\":" + web3::NewsJson() +
                       ",\"fiat\":\"" + web3::FiatCode() + "\",\"fiat_symbol\":\"" +
                       web3::FiatSymbol() + "\",\"pin_custom\":" +
                       (web3::PinIsCustom() ? "true" : "false") + ",\"evm\":" +
                       web3::EvmConfigJson() + ",\"news_cfg\":" + news_cfg +
                       ",\"price_source\":\"" + web3::PriceSource() + "\",\"cg_base\":\"" + cg_esc + "\"" +
                       ",\"screen_page_sec\":" + std::to_string(web3::ScreenPageSec()) +
                       ",\"lang\":\"" + lang + "\"";
    char colors[64];
    snprintf(colors, sizeof(colors), ",\"up_color\":\"#%06lX\",\"down_color\":\"#%06lX\"}",
             (unsigned long)web3::UpColor(), (unsigned long)web3::DownColor());
    json += colors;
    return SendJson(req, json);
}

esp_err_t HandleAdd(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    bool has_alias = false;
    bool has_addr = false;
    std::string alias = fields.Str("alias", &has_alias);
    std::string addr = fields.Str("addr", &has_addr);
    if (!has_alias || !has_addr) {
        return SendOk(req, false, "参数缺失");
    }
    std::string error;
    bool ok = web3::AddWallet(alias, addr, error);
    if (ok) {
        web3::RequestRefresh();
    }
    return SendOk(req, ok, error);
}

esp_err_t HandleDelete(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    bool found = false;
    std::string addr = fields.Str("addr", &found);
    if (!found) {
        return SendOk(req, false, "参数缺失");
    }
    return SendOk(req, web3::RemoveWallet(addr), "地址不存在");
}

esp_err_t HandleRefresh(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    web3::RequestRefresh();
    return SendOk(req, true, "");
}

esp_err_t HandlePin(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    bool found = false;
    std::string pin = fields.Str("pin", &found);
    if (!found || !IsSixDigits(pin)) {
        return SendOk(req, false, "配对码必须是 6 位数字");
    }
    std::string error;
    return SendOk(req, web3::SetPin(pin, error), error);
}

esp_err_t HandleFiat(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    bool found = false;
    std::string fiat = fields.Str("fiat", &found);
    if (!found) {
        return SendOk(req, false, "参数缺失");
    }
    std::string error;
    bool ok = web3::SetFiat(fiat, error);
    if (ok) {
        web3::RequestRefresh();
    }
    return SendOk(req, ok, error);
}

esp_err_t HandlePriceSource(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    std::string cg_base = fields.Str("cg_base");
    std::string error;
    bool ok = web3::SetPriceSource("coingecko", cg_base, error);
    if (ok) {
        web3::RequestRefresh();
    }
    return SendOk(req, ok, error);
}

esp_err_t HandleScreenCfg(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        return SendOk(req, false, "请求体无效");
    }
    cJSON* sec = cJSON_GetObjectItem(root, "page_sec");
    int page_sec = cJSON_IsNumber(sec) ? sec->valueint : 5;
    cJSON_Delete(root);
    std::string error;
    return SendOk(req, web3::SetScreenPageSec(page_sec, error), error);
}

esp_err_t HandleLang(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        return SendOk(req, false, "请求体无效");
    }
    cJSON* lang_item = cJSON_GetObjectItem(root, "lang");
    std::string lang = cJSON_IsString(lang_item) ? lang_item->valuestring : "zh";
    cJSON_Delete(root);
    if (lang != "zh" && lang != "en") lang = "zh";
    if (::SaveLang(lang)) {  // Use global namespace (anonymous namespace functions)
        return SendOk(req, true, "");
    }
    return SendOk(req, false, "保存失败");
}

esp_err_t HandleColors(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        return SendOk(req, false, "请求体无效");
    }
    cJSON* mode = cJSON_GetObjectItem(root, "mode");
    uint32_t up_color = kDefaultUpColor;     // 0x7CFF8A 绿
    uint32_t down_color = kDefaultDownColor; // 0xFF6F6A 红
    if (cJSON_IsString(mode) && std::string(mode->valuestring) == "cn") {
        up_color = 0xFF6F6A;    // 红涨绿跌：涨=红
        down_color = 0x7CFF8A;  // 跌=绿
    }
    cJSON_Delete(root);
    std::string error;
    return SendOk(req, web3::SetColors(up_color, down_color, error), error);
}

esp_err_t HandleTtsTest(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        return SendOk(req, false, "请求体无效");
    }
    cJSON* text_item = cJSON_GetObjectItem(root, "text");
    std::string text = cJSON_IsString(text_item) ? text_item->valuestring : "";
    cJSON_Delete(root);
    if (text.empty()) {
        return SendOk(req, false, "文本不能为空");
    }
    // SpeakerTask synthesizes once; synthesizing here too would waste a request.
    web3::NotifyNewsText("TTS测试：" + text, true, 0);
    return SendOk(req, true, "");
}

esp_err_t HandleRpcAdd(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    std::string error;
    bool ok = web3::AddRpc(fields.Str("name"), fields.Str("url"), fields.Str("key"),
                           fields.Str("symbol"), error);
    if (ok) {
        web3::RequestRefresh();
    }
    return SendOk(req, ok, error);
}

esp_err_t HandleRpcDelete(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    return SendOk(req, web3::RemoveRpc(fields.Str("name")), "RPC 不存在");
}

esp_err_t HandleRpcToggle(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    bool ok = web3::SetRpcEnabled(fields.Str("name"), fields.Bool("enabled", true));
    if (ok) {
        web3::RequestRefresh();
    }
    return SendOk(req, ok, "RPC 不存在");
}

esp_err_t HandleTokenPreset(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    std::string error;
    bool ok = web3::SetPresetToken(fields.Str("rpc"), fields.Str("symbol"),
                                   fields.Bool("enabled", true), error);
    if (ok) {
        web3::RequestRefresh();
    }
    return SendOk(req, ok, error);
}

esp_err_t HandleTokenAdd(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    std::string error;
    bool ok = web3::AddCustomToken(fields.Str("rpc"), fields.Str("addr"), fields.Str("symbol"),
                                   fields.Str("decimals"), error);
    if (ok) {
        web3::RequestRefresh();
    }
    return SendOk(req, ok, error);
}

esp_err_t HandleTokenDelete(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    Fields fields(body);
    return SendOk(req, web3::RemoveToken(fields.Str("rpc"), fields.Str("addr")), "代币不存在");
}

esp_err_t HandleNewsCfg(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    web3::NewsBroadcastConfig cfg = web3::GetNewsBroadcastConfig();
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        return SendOk(req, false, "请求体无效");
    }
    cJSON* realtime = cJSON_GetObjectItem(root, "realtime_enabled");
    cJSON* poll = cJSON_GetObjectItem(root, "poll_sec");
    cJSON* digest = cJSON_GetObjectItem(root, "digest_enabled");
    cJSON* digest_min = cJSON_GetObjectItem(root, "digest_min");
    cJSON* voice = cJSON_GetObjectItem(root, "voice");
    cJSON* speed = cJSON_GetObjectItem(root, "speed");
    if (cJSON_IsBool(realtime)) cfg.realtime_enabled = cJSON_IsTrue(realtime);
    if (cJSON_IsNumber(poll)) cfg.poll_sec = poll->valueint;
    if (cJSON_IsBool(digest)) cfg.digest_enabled = cJSON_IsTrue(digest);
    if (cJSON_IsNumber(digest_min)) cfg.digest_min = digest_min->valueint;
    if (cJSON_IsString(voice) && voice->valuestring[0] != '\0') cfg.voice = voice->valuestring;
    if (cJSON_IsNumber(speed)) cfg.speed = speed->valueint;
    cJSON_Delete(root);
    std::string error;
    return SendOk(req, web3::SetNewsBroadcastConfig(cfg, error), error);
}

bool StartWebServer() {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = kPort;
    cfg.max_uri_handlers = 24;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;

    httpd_handle_t server = nullptr;
    if (httpd_start(&server, &cfg) != ESP_OK) {
        return false;
    }

// Forward declarations for all HTTP handlers
esp_err_t HandleRoot(httpd_req_t* req);
esp_err_t HandleLogin(httpd_req_t* req);
esp_err_t HandleState(httpd_req_t* req);
esp_err_t HandleAdd(httpd_req_t* req);
esp_err_t HandleDelete(httpd_req_t* req);
esp_err_t HandleRefresh(httpd_req_t* req);
esp_err_t HandlePin(httpd_req_t* req);
esp_err_t HandleFiat(httpd_req_t* req);
esp_err_t HandlePriceSource(httpd_req_t* req);
esp_err_t HandleScreenCfg(httpd_req_t* req);
esp_err_t HandleColors(httpd_req_t* req);
esp_err_t HandleLang(httpd_req_t* req);
esp_err_t HandleTtsTest(httpd_req_t* req);
esp_err_t HandleRpcAdd(httpd_req_t* req);
esp_err_t HandleRpcDelete(httpd_req_t* req);
esp_err_t HandleRpcToggle(httpd_req_t* req);
esp_err_t HandleTokenPreset(httpd_req_t* req);
esp_err_t HandleTokenAdd(httpd_req_t* req);
esp_err_t HandleTokenDelete(httpd_req_t* req);
esp_err_t HandleNewsCfg(httpd_req_t* req);
esp_err_t HandleIconUpload(httpd_req_t* req);
esp_err_t HandleIconDelete(httpd_req_t* req);

    const struct {
        const char* uri;
        httpd_method_t method;
        esp_err_t (*handler)(httpd_req_t*);
    } routes[] = {
        {"/", HTTP_GET, HandleRoot},
        {"/api/login", HTTP_POST, HandleLogin},
        {"/api/state", HTTP_GET, HandleState},
        {"/api/wallets", HTTP_POST, HandleAdd},
        {"/api/wallets/delete", HTTP_POST, HandleDelete},
        {"/api/refresh", HTTP_POST, HandleRefresh},
        {"/api/pin", HTTP_POST, HandlePin},
        {"/api/fiat", HTTP_POST, HandleFiat},
        {"/api/price_source", HTTP_POST, HandlePriceSource},
        {"/api/screen_cfg", HTTP_POST, HandleScreenCfg},
        {"/api/colors", HTTP_POST, HandleColors},
        {"/api/lang", HTTP_POST, HandleLang},
        {"/api/tts_test", HTTP_POST, HandleTtsTest},
        {"/api/rpc", HTTP_POST, HandleRpcAdd},
        {"/api/rpc/delete", HTTP_POST, HandleRpcDelete},
        {"/api/rpc/toggle", HTTP_POST, HandleRpcToggle},
        {"/api/token", HTTP_POST, HandleTokenAdd},
        {"/api/token/preset", HTTP_POST, HandleTokenPreset},
        {"/api/token/delete", HTTP_POST, HandleTokenDelete},
        {"/api/news_cfg", HTTP_POST, HandleNewsCfg},
        {"/api/icon/upload", HTTP_POST, HandleIconUpload},
        {"/api/icon/delete", HTTP_POST, HandleIconDelete},
    };
    for (const auto& route : routes) {
        httpd_uri_t uri = {};
        uri.uri = route.uri;
        uri.method = route.method;
        uri.handler = route.handler;
        httpd_register_uri_handler(server, &uri);
    }
    return true;
}

// 板级构造函数里 lwIP 可能还没起来，httpd_start 会失败；配网可能要几分钟，所以一直重试
// ===== Icon Upload Handlers =====

// 支持两种格式：
// 1. multipart/form-data (新): key + icon(file) - 前端文件上传
// 2. application/json (旧兼容): {key, data(base64)}
// ===== Icon Upload Handlers =====

// 支持两种格式：
// 1. multipart/form-data (新): key + icon(file) - 前端文件上传
// 2. application/json (旧兼容): {key, data(base64)}
// ===== Icon Upload Handlers =====

// 支持两种格式：
// 1. multipart/form-data (新): key + icon(file) - 前端文件上传
// 2. application/json (旧兼容): {key, data(base64)}
esp_err_t HandleIconUpload(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    if (req->content_len <= 0 || req->content_len > 60 * 1024) {
        return SendOk(req, false, "File too large (max 50KB) or empty");
    }

    char content_type[128] = {0};
    httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type));
    std::string ct(content_type);

    std::string key;
    std::vector<unsigned char> image_data;

    if (ct.find("multipart/form-data") != std::string::npos) {
        std::string boundary;
        size_t pos = ct.find("boundary=");
        if (pos != std::string::npos) {
            boundary = ct.substr(pos + 9);
        }
        if (boundary.empty()) {
            return SendOk(req, false, "Missing multipart boundary");
        }

        std::string body;
        if (!ReadBody(req, body)) {
            return SendOk(req, false, "Failed to read request body");
        }

        // 第一个 part 前没有 \r\n，所以用 --boundary（不带前导 \r\n）
        std::string delimiter = "--" + boundary;
        std::string end_delimiter = "--" + boundary + "--";

        size_t start_pos = body.find(delimiter);
        while (start_pos != std::string::npos && start_pos + delimiter.size() < body.size()) {
            start_pos += delimiter.size();
            if (body.substr(start_pos, 2) == "\r\n") start_pos += 2;

            size_t header_end = body.find("\r\n\r\n", start_pos);
            if (header_end == std::string::npos) break;
            std::string headers = body.substr(start_pos, header_end - start_pos);
            size_t data_start = header_end + 4;

            size_t next_delim = body.find(delimiter, data_start);
            if (next_delim == std::string::npos) next_delim = body.find(end_delimiter, data_start);
            if (next_delim == std::string::npos) break;

            size_t data_len = next_delim - data_start;
            if (data_len >= 2 && body.substr(next_delim - 2, 2) == "\r\n") {
                data_len -= 2;
            }

            std::string part_data = body.substr(data_start, data_len);

            if (headers.find("name=\"key\"") != std::string::npos) {
                key = part_data;
            } else if (headers.find("name=\"icon\"") != std::string::npos ||
                       headers.find("filename=") != std::string::npos) {
                image_data.assign(part_data.begin(), part_data.end());
            }

            start_pos = next_delim;
        }

        if (key.empty() || image_data.empty()) {
            return SendOk(req, false, "key and icon file are required");
        }
    } else {
        std::string body;
        if (!ReadBody(req, body)) {
            return SendOk(req, false, "Failed to read request body");
        }
        cJSON* root = cJSON_Parse(body.c_str());
        if (!root) {
            return SendOk(req, false, "Invalid JSON");
        }
        cJSON* key_item = cJSON_GetObjectItem(root, "key");
        cJSON* b64_item = cJSON_GetObjectItem(root, "data");
        key = cJSON_IsString(key_item) ? key_item->valuestring : "";
        std::string b64 = cJSON_IsString(b64_item) ? b64_item->valuestring : "";
        cJSON_Delete(root);

        if (key.empty() || b64.empty()) {
            return SendOk(req, false, "key and data are required");
        }

        size_t out_len = 0;
        std::vector<unsigned char> decoded((b64.size() * 3) / 4 + 4);
        if (mbedtls_base64_decode(decoded.data(), decoded.size(), &out_len,
                                  reinterpret_cast<const unsigned char*>(b64.data()), b64.size()) != 0) {
            return SendOk(req, false, "Base64 decode failed");
        }
        if (out_len > 50 * 1024 || out_len < 100) {
            return SendOk(req, false, "Image size must be 100B ~ 50KB");
        }
        decoded.resize(out_len);
        image_data = std::move(decoded);
    }

    for (char c : key) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
            return SendOk(req, false, "key must be lowercase alphanumeric");
        }
    }
    if (image_data.size() > 50 * 1024 || image_data.size() < 100) {
        return SendOk(req, false, "Image size must be 100B ~ 50KB");
    }

    // 确保 LittleFS 已挂载（图标目录可能尚未创建）
    fs_icons::Mount();
    std::string path = "/icons/icon/" + key + ".png";
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        return SendOk(req, false, "Failed to write file");
    }
    if (fwrite(image_data.data(), 1, image_data.size(), f) != image_data.size()) {
        fclose(f);
        unlink(path.c_str());
        return SendOk(req, false, "Incomplete write");
    }
    fclose(f);
    ESP_LOGI(kTag, "icon uploaded: %s (%zu bytes)", key.c_str(), image_data.size());
    return SendOk(req, true, "");
}

esp_err_t HandleIconDelete(httpd_req_t* req) {
    if (!Authorized(req)) {
        return Deny(req);
    }
    std::string body;
    if (!ReadBody(req, body)) {
        return SendOk(req, false, "请求体无效");
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) {
        return SendOk(req, false, "JSON 解析失败");
    }
    cJSON* key_item = cJSON_GetObjectItem(root, "key");
    std::string key = cJSON_IsString(key_item) ? key_item->valuestring : "";
    cJSON_Delete(root);
    if (key.empty()) {
        return SendOk(req, false, "key 不能为空");
    }
    std::string path = "/icons/icon/" + key + ".png";
    if (unlink(path.c_str()) == 0) {
        ESP_LOGI(kTag, "icon deleted: %s", key.c_str());
        return SendOk(req, true, "");
    }
    return SendOk(req, false, "文件不存在");
}

// 获取 STA 接口真实 IP（网络就绪后调用）
static std::string GetLocalIp() {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == nullptr) {
        // 尝试以太网
        netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    }
    if (netif == nullptr) return "";
    esp_netif_ip_info_t info = {};
    if (esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0) return "";
    char buf[16] = {0};
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&info.ip));
    return std::string(buf);
}

void AdminTask(void*) {
    // 等网络栈起来后再碰 httpd/lwIP，避免 tcpip 未初始化断言
    vTaskDelay(pdMS_TO_TICKS(5000));
    bool logged = false;
    for (;;) {
        if (StartWebServer()) {
            std::string ip = GetLocalIp();
            if (ip.empty()) {
                ESP_LOGI(kTag, "管理页已启动 http://<设备IP>:%d  配对码见启动日志", (int)kPort);
            } else {
                ESP_LOGI(kTag, "管理页已启动 http://%s:%d  配对码 %s", ip.c_str(), (int)kPort, g_expected_pin.c_str());
            }
            break;
        }
        if (!logged) {
            ESP_LOGW(kTag, "管理页暂未启动（端口 %d），等待网络就绪后重试", (int)kPort);
            logged = true;
        }
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
    vTaskDelete(nullptr);
}

}  // namespace

namespace web3 {

bool SetPin(const std::string& pin, std::string& err) {
    if (!IsSixDigits(pin)) {
        err = "配对码必须是 6 位数字";
        return false;
    }
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        err = "NVS 打开失败";
        return false;
    }
    esp_err_t result = nvs_set_str(handle, kNvsPinKey, pin.c_str());
    if (result == ESP_OK) {
        result = nvs_set_u8(handle, kNvsPinCustomKey, 1);
    }
    if (result == ESP_OK) {
        result = nvs_commit(handle);
    }
    nvs_close(handle);
    if (result != ESP_OK) {
        err = "保存失败（NVS 空间不足）";
        return false;
    }
    if (!BuildAuth(pin)) {
        err = "内部错误";
        return false;
    }
    // 串口是物理访问，改码后仍打印一次作为恢复手段
    ESP_LOGI(kTag, "配对码已更新 %s", pin.c_str());
    return true;
}

bool PinIsCustom() {
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    uint8_t custom = 0;
    bool ok = nvs_get_u8(handle, kNvsPinCustomKey, &custom) == ESP_OK && custom != 0;
    nvs_close(handle);
    return ok;
}

std::string ScreenPin() {
    if (PinIsCustom()) {
        return "";
    }
    int64_t now = esp_timer_get_time() / 1000;
    if (g_pin_visible_until_ms <= 0 || now > g_pin_visible_until_ms) {
        return "";
    }
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return "";
    }
    char buf[16] = {0};
    size_t len = sizeof(buf);
    bool ok = nvs_get_str(handle, kNvsPinKey, buf, &len) == ESP_OK && buf[0] != '\0';
    nvs_close(handle);
    return ok ? std::string(buf) : std::string();
}

int ScreenPageSec() {
    return LoadScreenPageSec();
}

bool SetScreenPageSec(int sec, std::string& err) {
    if (sec < 2 || sec > 30) {
        err = "翻页间隔需在 2~30 秒";
        return false;
    }
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        err = "NVS 打开失败";
        return false;
    }
    esp_err_t result = nvs_set_u8(handle, kNvsScreenPageKey, static_cast<uint8_t>(sec));
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result != ESP_OK) {
        err = "保存失败（NVS 空间不足）";
        return false;
    }
    return true;
}

const char* LangCode() {
    // 与 HandleLang 共享同一份缓存，API 切换后屏幕立即可见
    if (!g_lang_loaded) {
        g_lang_cache = LoadLang();
        g_lang_loaded = true;
    }
    return g_lang_cache.c_str();
}

bool SetLang(const std::string& lang, std::string& err) {
    if (lang != "zh" && lang != "en") {
        err = "语言必须是 zh 或 en";
        return false;
    }
    if (::SaveLang(lang)) {
        g_lang_cache = lang;
        g_lang_loaded = true;
        return true;
    }
    err = "保存失败";
    return false;
}

uint32_t UpColor() { return LoadColor(kNvsUpColorKey, kDefaultUpColor); }
uint32_t DownColor() { return LoadColor(kNvsDownColorKey, kDefaultDownColor); }

bool SetColors(uint32_t up, uint32_t down, std::string& err) {
    if (up > 0xFFFFFF || down > 0xFFFFFF) {
        err = "颜色值无效";
        return false;
    }
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        err = "NVS 打开失败";
        return false;
    }
    esp_err_t result = nvs_set_u32(handle, kNvsUpColorKey, up);
    if (result == ESP_OK) result = nvs_set_u32(handle, kNvsDownColorKey, down);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result != ESP_OK) {
        err = "保存失败（NVS 空间不足）";
        return false;
    }
    return true;
}

void Start() {
    static bool started = false;
    if (started) {
        return;
    }
    started = true;

    SelfCheck();

    std::string pin;
    if (!LoadOrCreatePin(pin) || !BuildAuth(pin)) {
        ESP_LOGE(kTag, "管理页配对码初始化失败，管理页将无法访问");
    } else {
        // 配对码只在本机串口可见；真实 IP 在网络就绪后由 AdminTask 打印
        ESP_LOGI(kTag, "管理页配对码 %s（IP 与完整地址见网络就绪日志）", pin.c_str());
    }

    StartBackgroundTask();
    xTaskCreate(AdminTask, "web3_admin", 4096, nullptr, 2, nullptr);
}

}  // namespace web3
