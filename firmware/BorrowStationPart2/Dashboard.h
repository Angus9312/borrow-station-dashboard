#pragma once

const char DASHBOARD[] = R"HTML(<!doctype html>
<html lang="zh-Hant">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>器材借還站</title>
<style>
:root{color-scheme:light; font:16px system-ui; color:#162d2b; background:#edf2ef}
body{max-width:850px; margin:6vh auto; padding:0 18px}
h1{margin:0 0 10px} #connection{margin:0 0 24px; color:#435e58}
dl{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));gap:12px;padding:0}
dl div{background:white;border:1px solid #d5dfda;border-radius:12px;padding:16px}
dt,th{color:#435e58} dd{margin:7px 0 0;font-weight:700;font-size:1.15rem}
section{background:white;border:1px solid #d5dfda;border-radius:12px;padding:16px;margin-top:20px}
h2{font-size:1.12rem;margin:0 0 12px} table{width:100%;border-collapse:collapse;text-align:left}
th,td{border-bottom:1px solid #e1e8e3;padding:8px 4px;font-size:.9rem}
#streamHelp{margin:0;color:#435e58} #streamAddress{width:100%;box-sizing:border-box;margin-top:10px;padding:9px;font:inherit;border:1px solid #829a91;border-radius:6px}
</style>
<main>
<h1>器材借還站</h1>
<p id="connection" role="status">等待開發板回應</p>
<dl>
<div><dt>超音波距離</dt><dd id="distance">—</dd></div>
<div><dt>相機</dt><dd id="camera">—</dd></div>
<div><dt>人物辨識</dt><dd id="person">—</dd></div>
<div><dt>器材狀態</dt><dd id="holder">—</dd></div>
<div><dt>電腦錄影訊號</dt><dd id="record">—</dd></div>
</dl>
<section>
<h2><label for="streamAddress">RTSP 即時影像</label></h2>
<p id="streamHelp">相機啟動後顯示串流網址。</p>
<input id="streamAddress" type="text" readonly hidden aria-describedby="streamHelp">
</section>
<section>
<h2>最近事件</h2>
<table>
<thead><tr><th scope="col">開機後</th><th scope="col">場次</th><th scope="col">事件</th><th scope="col">借用者</th></tr></thead>
<tbody id="events"></tbody>
</table>
</section>
</main>
<script>
const cameras = {on:'運作中', starting:'啟動中', off:'待機', no_inference:'等待相機畫面', start_failed:'啟動失敗'};
const labels = {
  camera_start:'啟動相機', camera_ready:'相機收到畫面', camera_error:'相機啟動失敗', camera_stop:'相機待機',
  inference_timeout:'辨識等待逾時', person_detected:'辨識到人',
  visit_without_swipe:'有人出現，無成功刷卡', enrolled:'測試磁扣已登記',
  borrow:'借出', return:'歸還', unknown_tag:'未登記磁扣', held_by_other:'由他人借用中'
};
const set = (id, value) => { document.getElementById(id).textContent = value; };
const streamAddress = document.getElementById('streamAddress');
streamAddress.addEventListener('click', () => streamAddress.select());
function showStream(station) {
  const port = station.port;
  const live = Number.isInteger(port) && port > 0 && port <= 65535;
  const url = live ? 'rtsp://' + location.hostname + ':' + port + '/' : '';
  streamAddress.hidden = !live;
  if (streamAddress.value !== url) streamAddress.value = url;
  let help = '相機啟動後顯示串流網址。';
  if (live) {
    help = station.preview
      ? '預覽模式。複製網址到 VLC 的「開啟網路串流」。'
      : '複製網址到 VLC 的「開啟網路串流」。';
  } else if (station.camera !== 'off') {
    help = '相機已觸發，串流暫時無法取得。';
  }
  set('streamHelp', help);
}
async function refresh() {
  try {
    const response = await fetch('/status', {cache:'no-store'});
    if (!response.ok) throw Error();
    const station = await response.json();
    set('connection', station.rfid ? '開發板已連線 · RFID 就緒' : '開發板已連線 · 等待 RFID');
    set('distance', station.distanceCm === null ? '無有效回波' : station.distanceCm + ' cm');
    set('camera', cameras[station.camera] || '—');
    set('person', station.person ? '偵測到人' : '—');
    set('holder', station.holder === '-' ? '可借用' : station.holder + ' 借用中');
    set('record', station.record ? '請求錄影' : '待機');
    showStream(station);
    const rows = station.events.map(event => {
      const row = document.createElement('tr');
      for (const value of [(event.ms / 1000).toFixed(1) + ' 秒', event.session || '—',
                           labels[event.action] || event.action, event.borrower]) {
        const cell = row.insertCell();
        cell.textContent = value === '-' ? '—' : value;
      }
      return row;
    });
    document.getElementById('events').replaceChildren(...rows);
  } catch {
    set('connection', '開發板暫未回應 · 保留上次資料');
  } finally {
    setTimeout(refresh, 600);
  }
}
refresh();
</script>
</html>)HTML";
