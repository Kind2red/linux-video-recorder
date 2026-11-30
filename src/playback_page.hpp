#pragma once
// 页面只是回放入口，视频数据由C++服务通过HTTP Range按需发送。
inline constexpr const char* playback_page = R"HTML(<!doctype html>
<html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>录像回放</title><style>
body{font:16px system-ui;background:#f4f6f8;color:#172333;max-width:1000px;margin:32px auto;padding:0 20px}
video{background:#111;width:100%;max-height:480px;border-radius:10px}header,p{margin:16px 0}
table{width:100%;border-collapse:collapse;background:white}th,td{text-align:left;padding:12px;border-bottom:1px solid #ddd}
button,input{font:inherit;padding:8px;margin:4px}button{cursor:pointer}#message{color:#454f61}
</style><h1>录像回放</h1><p>查看已经保存的录像，选择一段播放。时间筛选使用 UTC，北京时间减去 8 小时。</p>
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
</script></html>)HTML";
