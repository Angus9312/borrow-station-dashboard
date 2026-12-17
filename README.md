# 器材借還站 Part 2

AMB82-MINI 讀取超音波距離與 RFID 磁扣，並用 YOLOv7-Tiny 偵測人物及瓶類。Mac 上的網頁顯示即時距離、相機影像和借還紀錄。相機關閉時，網頁會清除影像。借用者由 RFID 磁扣辨識，器材名稱在韌體設定，本專案預設為「水壺」。

## 原始碼與必要函式庫

| 檔案 | 用途 |
| --- | --- |
| [BorrowStationPart2.ino](firmware/BorrowStationPart2/BorrowStationPart2.ino) | 讀取超音波感測器、管理借還與相機、提供狀態及 RTSP 影像。 |
| [RfidReader.h](firmware/BorrowStationPart2/RfidReader.h) | 本專案的 RC522 讀卡程式，已隨原始碼附上。 |
| [Dashboard.h](firmware/BorrowStationPart2/Dashboard.h) | AMB82 內建的簡易狀態頁。 |
| [StationConfig.example.h](firmware/BorrowStationPart2/StationConfig.example.h) | Wi-Fi、器材名稱與距離門檻的設定範本。 |
| [server.py](server.py) 與 [web/](web/) | Mac 本機伺服器、影像轉接、SQLite 借還紀錄與網頁介面。 |
| [recordings.py](recordings.py) | 管理相機錄影暫存，依場次的 RFID 借出結果決定是否保留。 |

- **Arduino IDE 2.x 與 Realtek AmebaPro2**。測試版本為 `4.0.9-build20250805`。透過 Arduino IDE 的「開發板管理員」安裝，會一併取得 WiFi、Multimedia（`VideoStream`、`VideoStreamOverlay`、`RTSP`、`StreamIO`）、NeuralNetwork（`NNObjectDetection`）、lwIP，以及 YOLO 模型套件。RC522 使用隨專案附上的 `RfidReader.h`，可直接編譯。
- **Python 3.10 以上與 FFmpeg**。Mac 端已用 Python `3.13.5` 和 FFmpeg `8.0` 驗證。Python 端使用標準函式庫（包含 `sqlite3`），前端使用瀏覽器內建功能。如果 Mac 已安裝 Homebrew，可用 `brew install python ffmpeg`。安裝後執行 `python3 --version` 和 `ffmpeg -version` 確認。

在 Arduino IDE 的「偏好設定」將下列網址加入「額外的開發板管理員網址」，再搜尋 `Ameba`，安裝上述版本，選擇 `AMB82-MINI`。詳細步驟見 [Realtek AMB82-MINI 安裝指南](https://ameba-doc-arduino-sdk.readthedocs-hosted.com/en/latest/ameba_pro2/amb82-mini/Getting_Started/Getting%20Started%20with%20Ameba.html)。

```text
https://raw.githubusercontent.com/Ameba-AIoT/ameba-arduino-pro2/dev/Arduino_package/package_realtek_amebapro2_early_index.json
```

## 接線

材料包含 AMB82-MINI、相容的相機模組與天線、3.3 V 相容的超音波感測器、RC522、ISO 14443-A 測試磁扣及 USB 資料線。更換感測器接線前先斷電。

| 模組 | 模組腳位 | AMB82-MINI 腳位 |
| --- | --- | --- |
| RC522 | `3.3V`、`GND` | `VDD33`、`GND` |
| RC522 | `SDA/SS`、`MOSI`、`MISO`、`SCK`、`RST` | `D12`、`D13`、`D14`、`D15`、`D6` |
| RC522 | `IRQ` | 留空 |
| 超音波感測器（3.3 V 相容） | `VCC`、`GND` | `VDD33`、`GND` |
| 超音波感測器 | `TRIG`、`ECHO` | `D2`、`D1` |

表中的超音波供電適用於支援 3.3 V 的版本。若模組輸出 5 V 的 `ECHO`，須先把電平轉成 3.3 V 再接 `D1`。鏡頭排線與天線接到板上對應的接頭，並在 Arduino IDE 選擇實際鏡頭型號。

## 燒錄 AMB82

1. 在 `firmware/BorrowStationPart2/` 複製 `StationConfig.example.h`，將副本命名為 `StationConfig.h`。在副本的 `wifiName`、`wifiPassword` 填入 Wi-Fi 名稱及密碼。預設器材為「水壺」，相機觸發距離為 `60 cm`。Git 會忽略 `StationConfig.h`，讓 Wi-Fi 設定保存在各自的電腦。
2. 用 Arduino IDE 開啟 `firmware/BorrowStationPart2/BorrowStationPart2.ino`，選擇 `AMB82-MINI`、USB 序列埠和實際鏡頭。此版本以 `JXF37` 鏡頭選項編譯驗證。上傳設定採用 `Upload Speed = 1000000`、`Auto Flash Mode = Disable`、`Erase All Flash Memory = Disable`。
3. 關閉序列監控，按住板上的 `DOWNLOAD`，按一下並放開 `RESET`，最後放開 `DOWNLOAD`，再按 Arduino IDE 的「上傳」。上傳完成後按一下 `RESET`，以 `115200 baud` 開啟序列監控。從 `[WEB]` 取得板子的 IP，並確認有 `[RFID] READY`。

## 啟動看板

1. 讓 Mac 與 AMB82 連到同一個區網。
2. 在本資料夾雙擊 `開啟看板.command`，或開啟終端機並執行下列指令。把範例 IP 改成序列監控的 `[WEB]` 位址。

   ```sh
   python3 server.py --board 192.168.1.100 --open
   ```

3. 在 Mac 開啟 `http://127.0.0.1:8765/`。若啟動時未帶 IP，可在網頁輸入後按「連線」。使用期間保持終端機開著。

## 重現借還與辨識

1. 序列監控選擇 `New Line`，送出 `learn a` 後刷一下磁扣，將該卡登記為使用者 A。第二顆磁扣可用 `learn b` 登記。板子重新開機後須重新登記。
2. 移開磁扣後再刷一下，網頁會新增「水壺、使用者 A、借出」。移開後刷同一顆磁扣，網頁會新增「歸還」。
3. 將物體移入預設的 `60 cm` 感測範圍，查看距離和即時影像。辨識到人物時會顯示綠色 `Person` 框，辨識到瓶類時會顯示黃色 `Bottle` 框。模型的 `Bottle` 是一般瓶類，辨識結果會隨外形、角度和光線改變。移出感測範圍後，畫面會隨相機關閉而消失。

看板將收到的資料儲存在 `data/loans.sqlite3`。按「清除所有歷史紀錄」並確認即可刪除看板紀錄，之後的刷卡會繼續記錄。開發板只保留最近 12 筆事件供看板讀取，板子重啟會清除這段暫存。看板資料庫保存在各自的電腦上。

## 自動錄影

保持 Mac 上的看板程式執行。看板收到相機串流後，即使尚未偵測到人，也會開始暫存影片。相機關閉時，看板依這段期間的刷卡結果處理整段影片。

- 有成功刷 RFID 借出時，捨棄整段影片，借出紀錄照常儲存。
- 無成功借出時，保留錄影到 `data/recordings/` 的 `.mkv` 檔，可用 VLC 開啟。歸還、未登記磁扣及刷卡失敗的場次也依這條規則保留。

影片沿用相機送出的 H.264 影像，會保留畫面中的 YOLO 框。相機啟動後，需等到第一個可用的串流畫面才能開始錄影。中斷連線後若能確認原場次結束，重新連線前後的片段可能分成多個檔案。如果關閉看板或無法確認場次如何結束，會捨棄未確認的暫存。新版韌體會在整個場次內保留「曾成功借出」狀態，避免開發板短期事件已被覆蓋時遺漏借出。
