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
.delete-button{color:#a62222}td:nth-child(3){max-width:260px;overflow-wrap:anywhere}
button:disabled{cursor:default;opacity:.5}#control-status{font-weight:bold}fieldset input{width:90px}
.storage{display:grid;grid-template-columns:repeat(auto-fit,minmax(190px,1fr));gap:12px;margin:20px 0}
.storage article{background:white;padding:16px;border:1px solid #ccd4df;border-radius:10px}
.storage strong{display:block;font-size:24px;margin:8px 0}.storage span{color:#454f61}
</style><h1>录像控制与回放</h1><p>查看已经保存的录像，选择一段播放。时间筛选使用 UTC，北京时间减去 8 小时。</p>
<section class="storage" aria-label="存储空间">
<article>视频文件总大小<strong id="video-bytes">—</strong><span id="video-count">正在统计</span></article>
<article>录像临时文件<strong id="temporary-bytes">—</strong><span id="temporary-count">正在写入或中断遗留</span></article>
<article>录像目录实际占用<strong id="directory-bytes">—</strong><span>含视频、索引及其他文件</span></article>
<article>所在文件系统可用<strong id="available-bytes">—</strong><span>WSL数值，非Windows宿主盘剩余量</span></article>
</section><p id="storage-note" role="status">统计全部录像目录，不受时间筛选影响；每5秒更新。</p>
<fieldset><legend>存储保护</legend><form id="storage-policy-form">
<label>录像容量上限（GiB，0不限制）<input id="max-storage-gib" type="number" min="0" max="16384" step="any" value="10" required></label>
<label>最低可用空间（GiB，0不保留）<input id="min-free-gib" type="number" min="0" max="16384" step="any" value="1" required></label><br>
<label><input id="auto-cleanup" type="checkbox" style="width:auto">开启循环清理：必要时永久删除最早的已完成录像</label>
<button id="save-storage-policy">保存策略</button></form>
<p id="policy-message" role="status">默认达到限制只停止录像，不自动删除。</p>
<p>容量含视频和正在写入的临时文件；最低可用空间为WSL文件系统数值。每秒检查，仅保护本服务启动的录像。</p></fieldset>
<fieldset><legend>摄像头来源</legend>
<form id="source-form"><label>视频地址 <input id="source-url" type="password" autocomplete="off" maxlength="2048" style="width:min(90%,700px)" placeholder="http://… 或 rtsp://…" required></label>
<button id="test-source" type="button">测试连接</button><button id="save-source">保存来源</button></form>
<label><input id="show-source" type="checkbox" style="width:auto">显示地址（可能包含密码）</label>
<p id="source-message" role="status">读取来源配置…</p><p>停止录像后才能测试或切换。测试会短暂连接设备，保存后下次录像生效；输入设备或桥接服务需保持运行。</p></fieldset>
<fieldset><legend>录像控制</legend><p id="control-status" role="status">正在连接服务…</p>
<form id="recorder-form"><label>总时长（秒）<input id="total-seconds" type="number" min="1" max="86400" value="60" required></label>
<label>每段（秒）<input id="segment-seconds" type="number" min="1" max="86400" value="5" required></label>
<label>重试次数<input id="retry-count" type="number" min="0" max="100" value="5" required></label>
<button id="start-recording" disabled>开始录像</button><button id="stop-recording" type="button" disabled>停止录像</button></form>
<p id="control-message">摄像头输入服务需保持运行；停止后会保存当前一段。</p></fieldset>
<video id="player" controls preload="metadata"></video><p id="playing">请选择录像</p>
<form id="filters"><label>开始时间 <input id="from" type="datetime-local" step="1"></label>
<label>结束时间 <input id="to" type="datetime-local" step="1"></label><button>查询 / 刷新</button></form>
<h2>录像管理</h2><p>序号按当前查询结果从1开始；重命名会修改实际文件及索引，不覆盖同名文件。</p><p>删除会永久移除所选录像，无法撤销。正在写入的临时文件不列在这里。</p><p id="management-message" role="status"></p>
<div id="batch-toolbar"><label><input type="checkbox" id="select-all">全选当前列表</label>
<button id="download-selected" disabled>打包下载所选</button><button id="delete-selected" class="delete-button" disabled>删除所选</button>
<span id="selected-summary">已选 0 项</span></div><p>每批最多100项；打包下载最多1 GiB，保留原目录结构。</p>
<p id="message" role="status"></p><table><thead><tr><th>选择</th><th>序号</th><th>文件名</th><th>开始时间 UTC</th><th>时长</th><th>大小</th><th>操作</th></tr></thead><tbody id="rows"></tbody></table>
<script>
const player=document.querySelector('#player'), message=document.querySelector('#message');
let storageBusy=false,bulkBusy=false;
let policyLoaded=false,policyDirty=false,policyError="";
const selection=new Map();let currentRecordings=[];
function updateSelection(){
  const values=[...selection.values()],available=values.filter(item=>item.available);
  document.querySelector('#selected-summary').textContent='已选 '+values.length+' 项，视频总大小 '+formatBytes(available.reduce((sum,item)=>sum+item.bytes,0));
  document.querySelector('#delete-selected').disabled=bulkBusy||!values.length;
  document.querySelector('#download-selected').disabled=bulkBusy||!values.length||available.length!==values.length;
  const eligible=currentRecordings.filter(item=>item.deletable),all=document.querySelector('#select-all');
  all.disabled=bulkBusy||!eligible.length;all.checked=!!eligible.length&&eligible.every(item=>selection.has(item.url));
  all.indeterminate=!all.checked&&eligible.some(item=>selection.has(item.url));
  for(const checkbox of document.querySelectorAll('.recording-select'))checkbox.disabled=bulkBusy||checkbox.dataset.selectable!=='true';
  for(const button of document.querySelectorAll('.delete-button,.rename-button'))if(button.id!=='delete-selected')button.disabled=bulkBusy;
}
function formatBytes(bytes){
  const units=['B','KiB','MiB','GiB','TiB'];let unit=0;
  while(bytes>=1024&&unit<units.length-1){bytes/=1024;unit++;}
  return bytes.toFixed(unit?2:0)+' '+units[unit];
}
async function refreshPolicy(fill=false){
  try{
    const response=await fetch('/api/storage/policy');if(!response.ok)throw Error('策略读取失败');
    const policy=await response.json();
    if(!policyLoaded||fill){
      document.querySelector('#max-storage-gib').value=Number((policy.max_bytes/(1024**3)).toFixed(9));
      document.querySelector('#min-free-gib').value=Number((policy.min_free_bytes/(1024**3)).toFixed(9));
      document.querySelector('#auto-cleanup').checked=policy.auto_delete;policyLoaded=true;
    }
    document.querySelector('#policy-message').textContent=policyError||(policyDirty?'设置尚未保存。':policy.message+(policy.deleted_count?'；本次服务累计清理 '+policy.deleted_count+' 项':''));
  }catch(error){document.querySelector('#policy-message').textContent='无法读取存储保护策略，请确认服务运行。';}
}
async function saveStoragePolicy(event){
  event.preventDefault();const auto=document.querySelector('#auto-cleanup').checked;
  if(auto&&!window.confirm('开启循环清理后，启动录像前或录像期间达到限制时，将永久删除当前录像目录中最早的已完成录像。此操作无法撤销。确认保存并开启？'))return;
  const button=document.querySelector('#save-storage-policy');button.disabled=true;
  try{
    const response=await fetch('/api/storage/policy',{method:'POST',
      headers:{'X-Recorder-Control':'1','Content-Type':'application/x-www-form-urlencoded'},
      body:new URLSearchParams({max_bytes:Math.round(Number(document.querySelector('#max-storage-gib').value)*1024**3),
        min_free_bytes:Math.round(Number(document.querySelector('#min-free-gib').value)*1024**3),auto_delete:auto?'1':'0',confirm_cleanup:auto?'1':'0'}).toString()});
    const data=await response.json();if(!response.ok)throw Error(data.error||'策略保存失败');
    policyDirty=false;policyError='';await refreshPolicy(true);
  }catch(error){policyError='保存失败：'+error.message;document.querySelector('#policy-message').textContent=policyError;}
  finally{button.disabled=false;}
}
async function refreshStorage(){
  if(storageBusy)return;storageBusy=true;
  try{
    const response=await fetch('/api/storage');if(!response.ok)throw Error('统计失败');
    const data=await response.json();
    document.querySelector('#video-bytes').textContent=formatBytes(data.video_bytes);
    document.querySelector('#video-count').textContent=data.video_count+' 个视频文件（含旧录像和测试视频）';
    document.querySelector('#temporary-bytes').textContent=formatBytes(data.temporary_bytes);
    document.querySelector('#temporary-count').textContent=data.temporary_count+' 个临时视频文件';
    document.querySelector('#directory-bytes').textContent=formatBytes(data.directory_allocated_bytes);
    document.querySelector('#available-bytes').textContent=formatBytes(data.filesystem_available_bytes);
    document.querySelector('#storage-note').textContent='统计整个录像目录，不受时间筛选影响；每5秒更新。'+
      (data.skipped_files?'部分文件未能读取，当前统计可能不完整。':'')+'最后更新：'+new Date().toLocaleTimeString();
  }catch(error){document.querySelector('#storage-note').textContent='空间统计更新失败，显示的数值可能已过期，请刷新重试。';}
  finally{storageBusy=false;}
}
player.addEventListener('error',()=>{message.textContent='无法播放。浏览器可能不支持此录像的编码，可下载后用系统播放器打开。';});
async function renameRecording(item){
  if(bulkBusy)return;
  let name=window.prompt('输入新文件名（保留.mp4后缀；同一批仍在录制时请先停止录像）',item.file);
  if(name===null)return;name=name.trim();if(!name)return;
  if(!name.endsWith('.mp4'))name+='.mp4';
  if(name===item.file)return;
  bulkBusy=true;updateSelection();const feedback=document.querySelector('#management-message');
  try{
    const response=await fetch('/api/recordings/rename',{method:'POST',headers:{'X-Recorder-Control':'1','Content-Type':'application/x-www-form-urlencoded'},
      body:new URLSearchParams({file:decodeURIComponent(item.url.slice(7)),version:item.version,name}).toString()});
    const data=await response.json();if(!response.ok)throw Error(data.error||'重命名失败');
    selection.delete(item.url);
    if(player.currentSrc&&new URL(player.currentSrc).pathname===new URL(item.url,location.href).pathname){
      const time=player.currentTime,paused=player.paused;player.src=data.url||item.url;
      player.addEventListener('loadedmetadata',()=>{player.currentTime=Math.min(time,player.duration||0);if(!paused)player.play().catch(()=>{});},{once:true});
      document.querySelector('#playing').textContent=data.file||item.file;
    }
    feedback.textContent='已重命名为：'+(data.file||item.file);
  }catch(error){feedback.textContent='重命名失败：'+error.message;}
  finally{bulkBusy=false;await refresh();}
}
async function refresh(){
  refreshPolicy();
  if(bulkBusy)return;
  refreshStorage();
  message.textContent='正在查询…';
  const params=new URLSearchParams();
  for(const key of ['from','to']){let v=document.getElementById(key).value;if(v){if(v.length===16)v+=':00';params.set(key,v+'Z');}}
  try{
    const response=await fetch('/api/recordings?'+params);
    const data=await response.json();if(!response.ok)throw Error(data.error||'查询失败');
    currentRecordings=data;
    const visible=new Map(data.map(item=>[item.url,item]));
    for(const [url,item] of selection){if(!visible.has(url)||visible.get(url).version!==item.version)selection.delete(url);else selection.set(url,visible.get(url));}
    const rows=document.querySelector('#rows');rows.replaceChildren();
    for(const [position,item] of data.entries()){
      const row=document.createElement('tr');
      const choice=document.createElement('td'),checkbox=document.createElement('input');checkbox.type='checkbox';
      checkbox.className='recording-select';checkbox.dataset.selectable=String(item.deletable);
      checkbox.setAttribute('aria-label','选择 '+item.file);checkbox.checked=selection.has(item.url);checkbox.disabled=!item.deletable;
      checkbox.onchange=()=>{
        if(checkbox.checked){
          if(selection.size>=100){checkbox.checked=false;document.querySelector('#management-message').textContent='每批最多100项，请减少选择。';return;}
          selection.set(item.url,item);
        }else selection.delete(item.url);
        updateSelection();
      };
      choice.append(checkbox);row.append(choice);
      const number=document.createElement('td');number.textContent=position+1;number.className='recording-number';row.append(number);
      for(const value of [item.file,item.started_utc,(item.duration_us/1e6).toFixed(3)+' 秒',(item.bytes/1024).toFixed(1)+' KB']){
        const cell=document.createElement('td');cell.textContent=value;row.append(cell);
      }
      const cell=document.createElement('td');
      if(item.available){
        const button=document.createElement('button');button.textContent='播放';
        button.onclick=()=>{player.src=item.url;document.querySelector('#playing').textContent=item.file;player.play().catch(()=>{});};
        const link=document.createElement('a');link.href=item.url;link.download=item.file;link.textContent='下载';
        cell.append(button,link);
        if(item.deletable){const rename=document.createElement('button');rename.textContent='重命名';rename.className='rename-button';rename.onclick=()=>renameRecording(item);cell.append(rename);}
      }else cell.textContent='文件已丢失';
      if(item.deletable){
        const remove=document.createElement('button');remove.className='delete-button';
        remove.textContent=item.available?'删除':'移除记录';remove.onclick=()=>removeRecording(item,remove);
        cell.append(remove);
      }
      row.append(cell);rows.append(row);
    }
    updateSelection();
    message.textContent=data.length?'共 '+data.length+' 段录像':'暂无匹配录像；请先完成一段录像，再刷新。';
  }catch(error){message.textContent='查询失败：'+error.message;}
}
async function removeRecording(item,button){
  const relative=decodeURIComponent(item.url.slice('/media/'.length));
  const prompt=item.available?'永久删除以下录像？\n'+relative+'\n大小：'+formatBytes(item.bytes)+'\n删除后无法撤销。':'移除已丢失文件的历史记录？\n'+relative;
  if(!window.confirm(prompt))return;
  button.disabled=true;
  const feedback=document.querySelector('#management-message');
  try{
    const response=await fetch('/api/recordings/delete',{method:'POST',
      headers:{'X-Recorder-Control':'1','Content-Type':'application/x-www-form-urlencoded'},
      body:new URLSearchParams({file:relative,version:item.version}).toString()});
    const result=await response.json();if(!response.ok)throw Error(result.error||'删除失败');
    if(player.currentSrc&&new URL(player.currentSrc).pathname===new URL(item.url,location.href).pathname){
      player.pause();player.removeAttribute('src');player.load();document.querySelector('#playing').textContent='请选择录像';
    }
    feedback.textContent=item.available?'已删除：'+item.file:'已移除记录：'+item.file;
    await refresh();
  }catch(error){feedback.textContent='删除失败：'+error.message;button.disabled=false;}
}
document.querySelector('#select-all').onchange=event=>{
  const eligible=currentRecordings.filter(item=>item.deletable);
  if(event.target.checked&&eligible.length>100){event.target.checked=false;document.querySelector('#management-message').textContent='当前列表超过100项，请先按时间筛选或逐项选择。';return;}
  selection.clear();if(event.target.checked)for(const item of eligible)selection.set(item.url,item);
  for(const checkbox of document.querySelectorAll('.recording-select')){
    const row=checkbox.closest('tr'),index=[...row.parentNode.children].indexOf(row);checkbox.checked=selection.has(currentRecordings[index].url);
  }
  updateSelection();
};
async function batchOperation(action){
  if(bulkBusy||!selection.size)return;
  const items=[...selection.values()],total=items.reduce((sum,item)=>sum+(item.available?item.bytes:0),0);
  const feedback=document.querySelector('#management-message');
  if(action==='download'&&(items.some(item=>!item.available)||total>1024*1024*1024)){
    feedback.textContent='请选择存在的视频，且每批视频总大小不超过1 GiB。';return;
  }
  if(action==='delete'&&!window.confirm('永久删除/移除所选 '+items.length+' 项？\n视频总大小：'+formatBytes(total)+'\n'+items.slice(0,10).map(item=>decodeURIComponent(item.url.slice(7))).join('\n')+(items.length>10?'\n其余 '+(items.length-10)+' 项…':'')+'\n删除后无法撤销。'))return;
  bulkBusy=true;updateSelection();feedback.textContent=action==='download'?'正在准备ZIP下载…':'正在批量删除…';
  try{
    const parameters=new URLSearchParams();for(const item of items){parameters.append('file',decodeURIComponent(item.url.slice(7)));parameters.append('version',item.version);}
    const response=await fetch('/api/recordings/'+action+'-batch',{method:'POST',
      headers:{'X-Recorder-Control':'1','Content-Type':'application/x-www-form-urlencoded'},body:parameters.toString()});
    const data=await response.json();if(!response.ok)throw Error(data.error||'批量操作失败');
    if(action==='download'){
      const link=document.createElement('a');link.href=data.url;link.download=data.filename;document.body.append(link);link.click();link.remove();
      feedback.textContent='已开始下载：'+items.length+' 段录像，ZIP大小 '+formatBytes(data.bytes)+'。支持下载器重复请求和分段续传；链接最长保留15分钟，准备新批次可能替换旧链接。';
    }else{
      const failed=data.results.filter(item=>!item.deleted),deleted=new Set(data.results.filter(item=>item.deleted).map(item=>item.file));
      for(const item of items)if(deleted.has(decodeURIComponent(item.url.slice(7)))){
        selection.delete(item.url);
        if(player.currentSrc&&new URL(player.currentSrc).pathname===new URL(item.url,location.href).pathname){player.pause();player.removeAttribute('src');player.load();document.querySelector('#playing').textContent='请选择录像';}
      }
      feedback.textContent='成功删除/移除 '+data.deleted_count+' 项，失败 '+data.failed_count+' 项。'+failed.map(item=>item.file+'：'+item.error).join('；');
    }
  }catch(error){feedback.textContent='批量操作失败：'+error.message;}
  finally{bulkBusy=false;await refresh();updateSelection();}
}
document.querySelector('#download-selected').onclick=()=>batchOperation('download');
document.querySelector('#delete-selected').onclick=()=>batchOperation('delete');
document.querySelector('#filters').onsubmit=event=>{event.preventDefault();refresh();};refresh();
let actionBusy=false, previousActive=false, ticks=0,controlError="";
const controlStatus=document.querySelector('#control-status'),controlMessage=document.querySelector('#control-message');
const startButton=document.querySelector('#start-recording'),stopButton=document.querySelector('#stop-recording');
const labels={idle:'未开始',starting:'正在连接视频源',recording:'录像中',reconnecting:'断线，正在重连',stopping:'正在停止并保存',stopped:'已停止',error:'录像异常退出',storage_stopped:'存储保护已停止录像'};
let sourceBusy=false;
async function loadSource(){
  try{const response=await fetch('/api/source');const data=await response.json();if(!response.ok)throw Error(data.error||'读取失败');
    document.getElementById('source-url').value=data.url;
    document.getElementById('source-message').textContent=data.url?'当前来源已加载；修改后请保存。':'尚未配置来源，请填写地址。';
  }catch(error){document.getElementById('source-message').textContent=error.message;}
}
async function sourceAction(test){
  if(sourceBusy)return;
  const input=document.getElementById('source-url');if(!input.reportValidity())return;
  sourceBusy=true;document.getElementById('source-message').textContent=test?'正在测试连接，请等待…':'正在保存…';
  for(const id of ['source-url','test-source','save-source'])document.getElementById(id).disabled=true;
  startButton.disabled=true;
  try{
    const response=await fetch(test?'/api/source/test':'/api/source',{method:'POST',headers:{'X-Recorder-Control':'1','Content-Type':'application/x-www-form-urlencoded'},body:new URLSearchParams({url:input.value}).toString()});
    const data=await response.json();if(!response.ok)throw Error(data.error||'操作失败');
    document.getElementById('source-message').textContent=test?`连接成功：${data.codec}，${data.width} × ${data.height}。尚未保存修改。`:'来源已保存，下次录像使用此地址。';
  }catch(error){document.getElementById('source-message').textContent='操作失败：'+error.message;}
  finally{sourceBusy=false;await pollStatus();}
}
document.getElementById('source-form').onsubmit=event=>{event.preventDefault();sourceAction(false);};
document.getElementById('test-source').onclick=()=>sourceAction(true);
document.getElementById('show-source').onchange=event=>document.getElementById('source-url').type=event.target.checked?'text':'password';
loadSource();
async function pollStatus(){
  try{
    const response=await fetch('/api/recorder/status');if(!response.ok)throw Error('状态查询失败');
    const data=await response.json();
    controlStatus.textContent=data.enabled?(labels[data.state]||data.state):'此服务尚未启用录像控制';
    startButton.disabled=actionBusy||sourceBusy||!data.enabled||data.active;
    stopButton.disabled=actionBusy||!data.active||data.state==='stopping';
    for(const id of ['source-url','test-source','save-source'])document.getElementById(id).disabled=data.active||sourceBusy;
    if(!data.enabled)controlMessage.textContent='请先在摄像头来源面板保存视频地址。';
    else if(data.state==='error')controlMessage.textContent='录像进程退出码：'+data.exit_code+'。请检查输入服务、剩余空间或输出目录；可以重新开始。';
    else if(data.stop_reason)controlMessage.textContent=data.stop_reason;
    else if(data.directory)controlMessage.textContent='录像目录：'+data.directory;
    if(controlError)controlMessage.textContent=controlError;
    if((previousActive&&!data.active)||(data.active&&++ticks%5===0))refresh();
    previousActive=data.active;
  }catch(error){controlStatus.textContent='服务连接失败，请确认服务终端仍在运行。';startButton.disabled=true;stopButton.disabled=true;}
}
async function control(action){
  if(actionBusy)return;controlError='';actionBusy=true;startButton.disabled=true;stopButton.disabled=true;
  const options={method:'POST',headers:{'X-Recorder-Control':'1'}};
  if(action==='start'){
    options.headers['Content-Type']='application/x-www-form-urlencoded';
    options.body=new URLSearchParams({total_seconds:document.querySelector('#total-seconds').value,
      segment_seconds:document.querySelector('#segment-seconds').value,retries:document.querySelector('#retry-count').value}).toString();
  }
  try{
    const response=await fetch('/api/recorder/'+action,options),data=await response.json();
    if(!response.ok)throw Error(data.error||'操作失败');
  }catch(error){controlError='操作失败：'+error.message;controlMessage.textContent=controlError;}
  finally{actionBusy=false;await pollStatus();}
}
document.querySelector('#recorder-form').onsubmit=event=>{event.preventDefault();control('start');};
document.querySelector('#storage-policy-form').onsubmit=saveStoragePolicy;
for(const id of ['max-storage-gib','min-free-gib','auto-cleanup'])document.getElementById(id).onchange=()=>{policyDirty=true;policyError='';document.querySelector('#policy-message').textContent='设置尚未保存。';};
stopButton.onclick=()=>control('stop');pollStatus();setInterval(pollStatus,1000);setInterval(refreshStorage,5000);setInterval(refreshPolicy,5000);

</script></html>)HTML";
