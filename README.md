# AtlasPlanner — 玩家藏身處與祭祀輿圖路線規劃（POE2Fixer 插件）

自用


## 功能

### 玩家藏身處

- 「顯示藏身處獎勵視窗」：依獎勵分組列出目前載入區域中的玩家藏身處，
  顯示玩家名稱、座標與從最近可進入地圖算起的地圖數；可按獎勵或玩家名稱篩選。
- 「在藏身處上顯示獎勵標籤」：在藏身處節點上方畫出 `★ 獎勵名稱`。
- 從視窗選擇一個藏身處，會畫出從最近可進入地圖到該藏身處的路線（含起點圓環）。
- 資料來源：Atlas 節點 UI 元件中的 `PlayerAtlasHideout` 記錄
  （`NodeAddr + 0x3D8`，RewardRow + 0x20、RewardRow+0x1E 名稱指標），
  與 GameHelper 3.0.4 的 Atlas2 讀法相同。若遊戲改版導致藏身處欄位位移，
  可用「顯示診斷」查看 `hideout scan` 記錄。

### 祭祀輿圖路線

- 「預測祭祀詞綴」：在祭祀線模式、尚未提交起點時，滑鼠移到可進入的祭祀地圖上，
  對可到達的地圖顯示預測的 Rite 詞綴。
- 「君王之首路線規劃器」：從目前祭祀線的進行位置（已提交地圖的最後一張），
  或尚未選擇時的可選起點，列舉完整的祭祀路線；依自訂獎勵權重排序。
- 「獎勵權重」表：可編輯每種獎勵的權重（含 − / + 按鈕），
  路線分數為路徑上所有預測獎勵權重的總和；負數會把路線往後排。
  預設權重與 Atlas2 相同。
- 滑鼠勾選路線後，會在地圖上畫出該路線與每個未來節點的預測獎勵標籤。
- 預設使用目前遊戲版本（1.0）的 Rite 獎勵計算（WELL512 + 資格權重），
  與 POEFixer 公開的 ForetoldRewards 參考實作相同；獎勵顯示文字與
  預設權重沿用 Atlas2 的祭祀詞綴表。

### 診斷

- 「顯示診斷（寫檔＋console）」：寫入
  `Plugins/AtlasPlanner/config/atlasplanner_planner_diag.log`
  並同步到 POE2Fixer 記錄。內容包含祭祀路線摘要、藏身處掃描統計
  （`rewardRows`、`mapMatches`、`hideouts`）與路線可達數量。

## 安裝（本機）

1. 把 `Plugins\AtlasPlanner\` 整個資料夾放到 POE2Fixer 安裝目錄的
   `Plugins\` 下。
2. 重啟 POE2Fixer。
3. 在 Plugins 分頁啟用 **Atlas Planner**，開啟它的設定頁。


## 設定檔

第一次啟用後自動建立：

`Plugins\AtlasPlanner\config\settings.txt`

內容包含開關、篩選字串與所有獎勵權重。可以直接改檔，或在設定頁修改。
預設值：

- 顯示藏身處獎勵視窗：開
- 在藏身處上顯示獎勵標籤：關
- 預測祭祀詞綴：開
- 君王之首路線規劃器：開
- 顯示診斷：關


## 注意事項

- 藏身處讀取使用遊戲記憶體欄位 `NodeAddr + 0x3D8`；遊戲更新後若欄位位移，
  需要同步調整 `AtlasPlanner.cpp` 中的 `kAtlasPlayerHideoutOffset`。
- 祭祀獎勵演算只依賴 POE2Fixer `AtlasService` 提供的節點、連線、選擇向量、
  line seed 與資格權重，不直接讀祭祀面板記憶體。
- 祭祀詞綴在深層步驟是預估（與遊戲實際結果可能有差異）；本插件只讀取遊戲資料，
  不修改遊戲記憶體，也不做任何自動操作。
- 本插件與 Grinding Gear Games、POEFixer 官方無關，使用風險自負。

## 檔案

- `Plugins/AtlasPlanner/AtlasPlanner.cpp` — 插件主體
- `Plugins/AtlasPlanner/AP_Calc.h` — 祭祀獎勵共用演算
- `Plugins/AtlasPlanner/AP_CalcRows.inc` — 獎勵池與 Atlas2 預設權重
- `POEFixer/plugin_sdk/` — POE2Fixer Plugin SDK v6 標頭
- `POEFixer/imgui/` — 插件自行編譯的 Dear ImGui 1.93 原始碼
- `THIRD_PARTY_NOTICES.md` — 來源與致謝
