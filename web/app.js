"use strict";

const el = (id) => document.getElementById(id);
const cameraFeed = el("camera-feed");
const cameraLabels = {
  off: ["待機", "距離未達觸發條件"],
  starting: ["啟動中", "正在等待鏡頭畫面"],
  on: ["已開啟", "即時畫面已啟用"],
  no_inference: ["已開啟", "等待 YOLO 回應"],
  start_failed: ["啟動失敗", "請檢查鏡頭接線"],
};
const recordingLabels = {
  idle: "相機開啟時自動暫存錄影",
  waiting: "等待錄影串流",
  recording: "暫存錄影中",
  discarding: "本段已成功借出，影片於相機關閉後清除",
  discarded: "本段已成功借出，錄影已捨棄",
  interrupted: "錄影中斷，未保留影片",
  error: "未能儲存錄影，請確認 FFmpeg 與磁碟空間",
};

let addressLoaded = false;
let currentGeneration = null;
let history = { page: 1, pages: 1, count: -1, revision: null };
let historyRequest = 0;
let clearingHistory = false;
const clearHistoryButton = el("clear-history");
const clearHistoryDialog = el("clear-history-dialog");

function setChip(id, label, tone = "neutral") {
  const chip = el(id);
  chip.textContent = label;
  chip.dataset.tone = tone;
}

function showVideo(status) {
  const ready = status.online && status.cameraActive && status.videoReady;
  if (ready) {
    if (currentGeneration !== status.videoGeneration) {
      currentGeneration = status.videoGeneration;
      cameraFeed.src = "/video.mjpg?generation=" + currentGeneration;
    }
    cameraFeed.hidden = false;
    el("video-placeholder").hidden = true;
    setChip("video-status", "直播中", "good");
    return;
  }

  if (currentGeneration !== null) cameraFeed.removeAttribute("src");
  currentGeneration = null;
  cameraFeed.hidden = true;
  el("video-placeholder").hidden = false;
  if (!status.online) {
    el("video-message").textContent = "連線後可查看即時影像";
    setChip("video-status", "未連線");
  } else if (!status.cameraActive) {
    el("video-message").textContent = status.camera === "start_failed" ? "相機啟動失敗" : "相機目前待機";
    setChip("video-status", "待機");
  } else {
    el("video-message").textContent = status.videoAvailable ? "正在等待串流畫面…" : "請先在 Mac 安裝 FFmpeg";
    setChip("video-status", "等待影像", "warn");
  }
}

cameraFeed.addEventListener("error", () => {
  if (currentGeneration === null) return;
  currentGeneration = null;
  cameraFeed.hidden = true;
  cameraFeed.removeAttribute("src");
  el("video-message").textContent = "正在重新連線影像…";
  el("video-placeholder").hidden = false;
  setChip("video-status", "重新連線", "warn");
});

function showStatus(status) {
  if (!addressLoaded) {
    el("board-address").value = status.address || "";
    addressLoaded = true;
  }
  const online = status.online;
  el("connection").title = status.error || "";
  setChip("connection", online ? "開發板已連線" : (status.address ? "開發板未連線" : "等待設定"), online ? "good" : "neutral");
  const validDistance = online && Number.isFinite(status.distance);
  el("distance").textContent = validDistance ? status.distance : "—";
  el("distance-unit").hidden = !validDistance;
  el("threshold").textContent = online && Number.isFinite(status.threshold)
    ? (validDistance ? "觸發門檻 " : "無有效回波 · 門檻 ") + status.threshold + " cm"
    : "等待開發板回應";
  const camera = (online && cameraLabels[status.camera]) || ["—", "等待開發板回應"];
  el("camera").textContent = camera[0];
  el("camera-detail").textContent = camera[1];
  el("asset-label").textContent = status.asset || "水壺";
  el("holder").textContent = online ? (status.holder === "-" ? "可借用" : "由 " + status.holder + " 借用") : "—";
  el("holder-detail").textContent = online ? (status.rfid ? "可感應已登記磁扣" : "讀卡器尚未就緒") : "等待開發板回應";

  const detecting = online && status.camera === "on";
  setChip("person", detecting ? (status.person ? "已偵測" : "未偵測") : "—", detecting && status.person ? "good" : "neutral");
  const canDetectBottle = detecting && typeof status.bottle === "boolean";
  setChip("bottle", canDetectBottle ? (status.bottle ? "已偵測" : "未偵測") : "—", canDetectBottle && status.bottle ? "good" : "neutral");
  setChip("rfid", online ? (status.rfid ? "已就緒" : "未就緒") : "—", online ? (status.rfid ? "good" : "bad") : "neutral");
  el("detection-help").textContent = online && status.bottle === null
    ? "目前韌體支援人物框。更新韌體後可查看瓶類框。"
    : "綠框標示人物，黃框標示瓶類。";
  const recording = el("recording-status");
  const recordingLabel = status.recordingState === "saved"
    ? "已保留錄影 · " + status.recordingFile
    : recordingLabels[status.recordingState] || recordingLabels.idle;
  if (recording.textContent !== recordingLabel) recording.textContent = recordingLabel;
  showVideo(status);
}

const dateFormat = new Intl.DateTimeFormat("zh-TW", {
  year: "numeric", month: "2-digit", day: "2-digit", hour: "2-digit", minute: "2-digit", second: "2-digit", hour12: false,
});

function column(row, value) {
  const cell = row.insertCell();
  cell.textContent = value;
  return cell;
}

async function loadHistory(page = history.page) {
  const id = ++historyRequest;
  try {
    const response = await fetch("/api/history?page=" + page, { cache: "no-store" });
    if (!response.ok) throw new Error();
    const data = await response.json();
    if (id !== historyRequest) return;
    history = data;
    const body = el("history");
    body.replaceChildren();
    for (const event of data.rows) {
      const row = body.insertRow();
      const time = column(row, dateFormat.format(new Date(event.event_time)));
      time.title = event.time_estimated ? "依開發板運行時間估算" : "看板首次讀到事件的時間";
      column(row, event.asset);
      column(row, "使用者 " + event.borrower);
      const badge = document.createElement("span");
      badge.className = "action-label";
      badge.dataset.action = event.action;
      badge.textContent = event.action === "borrow" ? "借出" : "歸還";
      row.insertCell().append(badge);
    }
    if (data.rows.length === 0) {
      const cell = column(body.insertRow(), "成功刷卡借出或歸還後，紀錄會出現在這裡。");
      cell.colSpan = 4;
      cell.className = "empty-history";
    }
    el("history-count").textContent = data.count + " 筆";
    clearHistoryButton.disabled = clearingHistory || data.count === 0;
    el("history-pages").hidden = data.pages <= 1;
    el("page-number").textContent = data.page + " / " + data.pages;
    el("previous-page").disabled = data.page <= 1;
    el("next-page").disabled = data.page >= data.pages;
  } catch {
    if (id !== historyRequest) return;
    const cell = document.createElement("td");
    cell.colSpan = 4;
    cell.className = "empty-history";
    cell.textContent = "無法讀取借還紀錄";
    el("history").replaceChildren(document.createElement("tr"));
    el("history").firstChild.append(cell);
  }
}

el("previous-page").addEventListener("click", () => loadHistory(history.page - 1));
el("next-page").addEventListener("click", () => loadHistory(history.page + 1));

clearHistoryButton.addEventListener("click", () => {
  clearHistoryDialog.returnValue = "";
  clearHistoryDialog.showModal();
});

clearHistoryDialog.addEventListener("close", async () => {
  if (clearHistoryDialog.returnValue !== "clear" || clearingHistory) return;
  const message = el("history-message");
  clearingHistory = true;
  clearHistoryButton.disabled = true;
  message.hidden = true;
  try {
    const response = await fetch("/api/history", { method: "DELETE" });
    if (!response.ok) throw new Error();
    await loadHistory(1);
    message.textContent = "歷史紀錄已清除。";
    message.dataset.tone = "good";
  } catch {
    message.textContent = "無法清除歷史紀錄，請再試一次。";
    message.dataset.tone = "bad";
  } finally {
    message.hidden = false;
    clearingHistory = false;
    clearHistoryButton.disabled = history.count <= 0;
  }
});

el("connection-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  const message = el("connection-message");
  el("connect").disabled = true;
  message.hidden = true;
  try {
    const response = await fetch("/api/board", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ address: el("board-address").value }),
    });
    const result = await response.json();
    if (!response.ok) throw new Error(result.error);
    el("board-address").value = result.address;
    setChip("connection", "正在連線");
  } catch (error) {
    message.textContent = error.message || "無法設定開發板位址。";
    message.hidden = false;
  } finally {
    el("connect").disabled = false;
  }
});

async function poll() {
  try {
    const response = await fetch("/api/status", { cache: "no-store" });
    if (!response.ok) throw new Error();
    const status = await response.json();
    showStatus(status);
    if (status.historyRevision !== history.revision || status.historyCount !== history.count) await loadHistory();
  } catch {
    showStatus({ online: false, address: el("board-address").value });
    setChip("connection", "本機看板未連線", "bad");
  } finally {
    setTimeout(poll, 650);
  }
}

poll();
