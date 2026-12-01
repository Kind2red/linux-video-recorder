#pragma once
// 页面只是回放入口，视频数据由C++服务通过HTTP Range按需发送。
inline constexpr const char* playback_page = R"HTML(<!doctype html>
<html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>录像控制与回放</title><style>
body{font:16px system-ui;background:#f4f6f8;color:#172333;max-width:1000px;margin:32px auto;padding:0 20px}
video{background:#111;width:100%;max-height:480px;border-radius:10px}header,p{margin:16px 0}
table{width:100%;border-collapse:collapse;background:white}th,td{text-align:left;padding:12px;border-bottom:1px solid #ddd}
button,input{font:inherit;padding:8px;margin:4px}button{cursor:pointer}#message{color:#454f61}
fieldset{border:1px solid #ccd4df;border-radius:10px;margin:20px 0;background:white;padding:16px}
button:disabled{cursor:default;opacity:.5}#control-status{font-weight:bold}fieldset input{width:90px}
</style><h1>录像控制与回放</h1><p>查看已经保存的录像，选择一段播放。时间筛选使用 UTC，北京时间减去 8 小时。</p>
<fieldset><legend>录像控制</legend><p id="control-status" role="status">正在连接服务…</p>
<form id="recorder-form"><label>总时长（秒）<input id="total-seconds" type="number" min="1" max="86400" value="60" required></label>
<label>每段（秒）<input id="segment-seconds" type="number" min="1" max="86400" value="5" required></label>
<label>重试次数<input id="retry-count" type="number" min="0" max="100" value="5" required></label>
<button id="start-recording" disabled>开始录像</button><button id="stop-recording" type="button" disabled>停止录像</button></form>
<p id="control-message">摄像头输入服务需保持运行；停止后会保存当前一段。</p></fieldset>
<video id="player" controls preload="metadata"></video><p id="playing">请选择录像</p>
<form id="filters"><label>开始时间 <input id="from" type="datetime-local" step="1"></label>
<label>结束时间 <input id="to" type="datetime-local" step="1"></label><button>查询 / 刷新</button></form>
<p id="message" role="status"></p><table><thead><tr><th>开始时间 UTC</th><th>时长</th><th>大小</th><th>操作</th></tr></thead><tbody id="rows"></tbody></table>
<script>
const player=document.querySelector('#player'), message=document.querySelector('#message');
player.addEventListener('error',()=>{message.textContent='无法播放。浏览器可能不支持此录像的编码，可下载后用系统播放器打开。';});
async function refresh(){
  message.textContent='正在查询…';
  const params=new URLSearchParams();
  for(const key of ['from','to']){let v=document.getElementById(key).value;if(v){if(v.length===16)v+=':00';params.set(key,v+'Z');}}
  try{
    const response=await fetch('/api/recordings?'+params);
    const data=await response.json();if(!response.ok)throw Error(data.error||'查询失败');
    const rows=document.querySelector('#rows');rows.replaceChildren();
    for(const item of data){
      const row=document.createElement('tr');
      for(const value of [item.started_utc,(item.duration_us/1e6).toFixed(3)+' 秒',(item.bytes/1024).toFixed(1)+' KB']){
        const cell=document.createElement('td');cell.textContent=value;row.append(cell);
      }
      const cell=document.createElement('td');
      if(item.available){
        const button=document.createElement('button');button.textContent='播放';
        button.onclick=()=>{player.src=item.url;document.querySelector('#playing').textContent=item.file;player.play().catch(()=>{});};
        const link=document.createElement('a');link.href=item.url;link.download=item.file;link.textContent='下载';
        cell.append(button,link);
      }else cell.textContent='文件已丢失';
      row.append(cell);rows.append(row);
    }
    message.textContent=data.length?'共 '+data.length+' 段录像':'暂无匹配录像；请先完成一段录像，再刷新。';
  }catch(error){message.textContent='查询失败：'+error.message;}
}
document.querySelector('#filters').onsubmit=event=>{event.preventDefault();refresh();};refresh();
let actionBusy=false, previousActive=false, ticks=0;
const controlStatus=document.querySelector('#control-status'),controlMessage=document.querySelector('#control-message');
const startButton=document.querySelector('#start-recording'),stopButton=document.querySelector('#stop-recording');
const labels={idle:'未开始',starting:'正在连接视频源',recording:'录像中',reconnecting:'断线，正在重连',stopping:'正在停止并保存',stopped:'已停止',error:'录像异常退出'};
async function pollStatus(){
  try{
    const response=await fetch('/api/recorder/status');if(!response.ok)throw Error('状态查询失败');
    const data=await response.json();
    controlStatus.textContent=data.enabled?(labels[data.state]||data.state):'此服务尚未启用录像控制';
    startButton.disabled=actionBusy||!data.enabled||data.active;
    stopButton.disabled=actionBusy||!data.active||data.state==='stopping';
    if(!data.enabled)controlMessage.textContent='请在启动回放服务时用 --source 配置视频输入地址。';
    else if(data.state==='error')controlMessage.textContent='录像进程退出码：'+data.exit_code+'。请检查输入服务、剩余空间或输出目录；可以重新开始。';
    else if(data.directory)controlMessage.textContent='录像目录：'+data.directory;
    if((previousActive&&!data.active)||(data.active&&++ticks%5===0))refresh();
    previousActive=data.active;
  }catch(error){controlStatus.textContent='服务连接失败，请确认服务终端仍在运行。';startButton.disabled=true;stopButton.disabled=true;}
}
async function control(action){
  if(actionBusy)return;actionBusy=true;startButton.disabled=true;stopButton.disabled=true;
  const options={method:'POST',headers:{'X-Recorder-Control':'1'}};
  if(action==='start'){
    options.headers['Content-Type']='application/x-www-form-urlencoded';
    options.body=new URLSearchParams({total_seconds:document.querySelector('#total-seconds').value,
      segment_seconds:document.querySelector('#segment-seconds').value,retries:document.querySelector('#retry-count').value}).toString();
  }
  try{
    const response=await fetch('/api/recorder/'+action,options),data=await response.json();
    if(!response.ok)throw Error(data.error||'操作失败');
  }catch(error){controlMessage.textContent='操作失败：'+error.message;}
  finally{actionBusy=false;await pollStatus();}
}
document.querySelector('#recorder-form').onsubmit=event=>{event.preventDefault();control('start');};
stopButton.onclick=()=>control('stop');pollStatus();setInterval(pollStatus,1000);

</script></html>)HTML";
