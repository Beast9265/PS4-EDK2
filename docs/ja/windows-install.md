# PS4 に Windows を入れる手順

動作確認：PS4 Slim CUH-2100A（システムソフトウェア 12.50）、Windows 10 IoT Enterprise LTSC 2021（19044）、
Windows 11 IoT Enterprise LTSC 2024（26100）

> [!IMPORTANT]
> ドライバは Microsoft の署名を受けていない非公式ドライバです。パッケージは 2 種類あります。
>
> | パッケージ | 署名 | Secure Boot |
> |---|---|---|
> | `PS4-Windows-Drivers.zip` | インストール時に本体で作った証明書（`CN=PS4 UEFI Test`）で署名。Windows は**テスト署名モード**で動きます（デスクトップに「テストモード」と表示） | **オフ** |
> | `PS4-Windows-Drivers-CKS.zip` | このプロジェクトの証明書で署名済み。Windows の署名ポリシー（custom kernel signers、Windows 10 では非公式）で信頼させます | **オン** |
>
> 中のドライバは同じです。

> [!WARNING]
> **現状では CKS 版の使用は 99% おすすめできません。** CKS 版はテスト段階です。非常に不安定で、Windows を破壊する（起動しなくなる）可能性があります。
> テストモードを拒否するアンチチート付きのゲームを使う場合以外は、テスト署名版を使ってください。

## 必要なもの

- GoldHEN と **42EDK II** を入れた PS4（メインの README 参照）
- USB キーボード（とマウス）
- Windows 10 / 11 のインストール USB（8 GB 以上、Rufus か Media Creation Tool、GPT / UEFI）
- [最新リリース](https://github.com/NarYuki/PS4-EDK2/releases/latest)のドライバ zip のどちらかと `42EDK2-Dashboard.exe`（同じ USB に）
- 内蔵ドライブの空き容量（Windows 用ディスクイメージに 64 GB 以上）

## パッケージの中身

| フォルダー | 中身 |
|---|---|
| `installer` | Windows セットアップ用の `autounattend.xml` |
| `ps4gbe` | 有線 LAN（Marvell GbE） |
| `ps4sdio` | SD ホストと Bluetooth、Wi-Fi の土台。`sd8897_uapsta.bin`（Marvell のファームウェア） |
| `ps4wdi` | Wi-Fi（**Windows 10**、WPA2 と OWE） |
| `ps4wlan` | Wi-Fi（**Windows 11**、WiFiCx） |
| `ps4gpu` | GPU（Direct3D 9/11/12、Vulkan、OpenGL、H.264 デコード）と HDMI 音声（`ps4hda.inf`）。`uninstall.cmd` |
| `tools` | `Check-PS4SDIO.ps1`、`wu-pause.cmd` / `wu-resume.cmd`。`testsign.cmd`（通常版のみ） |
| `cks` | CKS 版のみ：`SiPolicy.p7b`、`Install-Ps4SiPolicy.ps1`、`Recover-Ps4Cks.cmd` |
| `ps4cks` | CKS 版のみ：`Enable-Ps4Cks.ps1` と、custom kernel signers を有効に保つ `ps4cks` ドライバ |

GPU のマイクロコードはパッケージに入っていません。起動時にファームウェアがドライバに渡します（ACPI の `PS4F` テーブル）。

## 1. Windows 用ディスクを作る

42EDK II の **ディスク** でディスクイメージ（`/data/4edk2/img/diskN.img`）を作成します。
全ブロックを書き込むので時間がかかります。PS4 用に常に 10 GiB は空けておきます。
UEFI はこのイメージを NVMe ディスクとして Windows に見せます。

## 2. USB の準備

（任意）zip の `installer\autounattend.xml` を USB のルートにコピーします。なくてもインストールできます。Windows 11 でハードウェア要件のチェックに引っかかる場合や、ネットワークなしで OOBE を進めたい場合に使います。セットアップの画面は通常どおり出ます。省くのは次だけです。

| | 通常版 | CKS 版 |
|---|---|---|
| CPU（Jaguar）、RAM、ストレージのチェック | 省く | 省く |
| TPM と Secure Boot のチェック | 省く | 省かない（fTPM と Secure Boot がオンのため） |
| OOBE でネットワークを必須にしない（`BypassNRO`） | する | する |

`ps4gbe` を入れるまでネットワークがないので、zip（または展開したフォルダー）と `42EDK2-Dashboard.exe` を USB に入れておきます。

## 3. Windows のインストール

1. USB を挿して 42EDK II →「起動」
2. ロゴで **F2 / Esc / ↓** を押して UEFI の Setup を開きます。
   - 通常版：**Secure Boot をオフ**
   - CKS 版：**Secure Boot はオンのまま**
3. USB から起動し、ディスクイメージ（空の NVMe ディスク）に Windows をインストールします。
4. 以後はイメージから Windows が起動します（システムソフトウェアに戻ったら毎回 42EDK II →「起動」）。

## 4. ダッシュボードでドライバを入れる

`42EDK2-Dashboard.exe` を開き、**Setup** を選びます。今の状態を調べて、次の手順を 1 つずつ出します。
終わった手順は出さず、再起動後は自動で開きます。

1. **ドライバパッケージ**：USB の zip かフォルダーを選びます（ネットにつながった後は最新リリースのダウンロードも可）。
2. 署名
   - 通常版：**Secure Boot オフ** → **テスト署名**（`bcdedit /set testsigning on`）→ 再起動
   - CKS 版：**Secure Boot オン** → **署名ポリシー**（`SiPolicy.p7b` を EFI システムパーティションへ、再起動）
     → **Custom kernel signers**（Windows 10 では一度セットアップモードで起動して設定し、その後 2 回再起動）
     → **CKS を維持**（`ps4cks`、再起動）
3. **ドライバ**：グラフィック、有線 LAN、SD と Bluetooth、Wi-Fi をまとめて入れます。

> [!WARNING]
> `ps4sdio`、`ps4wdi`、`ps4wlan`（SD ホスト・Bluetooth・Wi-Fi）は現状不安定で、Windows が停止することがあります
> （`MEMORY_MANAGEMENT` など）。入れることはおすすめしません。現状、ネットワークは有線 LAN（`ps4gbe`）で使ってください。

## 4（別の方法）. 手動で入れる

- 通常版：先に `tools\testsign.cmd` を実行します（管理者権限を求められ、再起動します）。
- CKS 版（Secure Boot オン）：管理者として `cks\Install-Ps4SiPolicy.ps1` を実行して再起動し、次に `ps4cks\enable.cmd` を実行します
  （Windows 10：セットアップモード経由で custom kernel signers を有効にし、`ps4cks` を入れます。その後 2 回再起動します）。

その後、各フォルダーの `install.cmd` をダブルクリックします（管理者権限を求められます）。ログは隣の `install.log` に出ます。
順番：`ps4gbe`、`ps4sdio`、`ps4wdi`（Windows 10）または `ps4wlan`（Windows 11）、`ps4gpu`。

おすすめ：`tools\wu-pause.cmd` で Windows Update のドライバ更新を止めます。`wu-resume.cmd` で戻せます。

## 5. GPU アクセラレーションを有効にする

ドライバを入れた直後は **GPU アクセラレーションは無効** です（`ps4gpu` は stage 0：画面表示だけで、GPU のレジスタには触りません）。
パッケージの `ps4gpu` フォルダーで、管理者のコマンドプロンプトから次を実行します。

```bat
set-stage.cmd 8
```

8 がフル機能（WDDM）で、**再起動が 2 回**必要です（1 回目で準備、2 回目から有効）。`set-stage.cmd 0` と 1 回の再起動で
表示だけに戻ります。1〜7 は問題の切り分け用の段階です。固まったり落ちたりした場合、次の起動からは `set-stage.cmd` を
もう一度実行するまで stage 0 に戻ります。ログは `set-stage.log` です。

## うまくいかないとき

- **ps4gpu を入れたら画面が出ない**：Windows をセーフモードで起動します（自動修復の画面から「詳細オプション → スタートアップ設定 → セーフモード」）。Basic Display で表示されるので、そこで `ps4gpu\uninstall.cmd` を実行します。
- **CKS 版で自動修復ループ**（`SrtTrail.txt` に `c:\sipolicy.p7b is corrupt` など）：自動修復の画面から「詳細オプション → トラブルシューティング → コマンド プロンプト」を開き、USB の `cks\Recover-Ps4Cks.cmd` を実行します。署名ポリシーを退避し、`ps4cks` を無効にします。

## アンインストール

`pnputil /enum-drivers` でパッケージ（`ps4*.inf`）を確認し、`pnputil /delete-driver oemNN.inf /uninstall` で削除します。
GPU ドライバは `ps4gpu\uninstall.cmd`。テストモードは `bcdedit /set testsigning off` で再起動すると解除されます。
