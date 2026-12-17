![PS4-EDK2 — PlayStation 4 向け UEFI ファームウェアと Windows ドライバ](../banner.png)

[English](../../README.md) · [最新版をダウンロード](https://github.com/NarYuki/PS4-EDK2/releases/latest) · [インストールガイド](windows-install.md) · [ビルド手順（英語）](../build.md)

# PS4-EDK2

PS4-EDK2 は、GoldHEN を導入した PlayStation 4 で Windows 10 / 11 を起動するためのプロジェクトです。
PS4 用アプリ **42EDK II** で内蔵ドライブに仮想ディスクを作成し、UEFI ファームウェアを起動します。
Windows からは、この仮想ディスクが NVMe ドライブとして認識されます。

> [!IMPORTANT]
> Windows ドライバは Microsoft の署名を受けていない非公式ドライバです。テスト署名版（**Secure Boot オフ**、テストモード）か、
> CKS 版（**Secure Boot オン**、custom kernel signers。Windows 10 では非公式な方法）のどちらかを使います。
> 動作を確認したのは PS4 Slim（CUH-2100A、システムソフトウェア 12.50）1 台です。

## はじめに

USB キーボードと Windows のインストール用 USB メモリを用意してください。
内蔵ドライブには、仮想ディスク用に 64 GB 以上、PS4 用に別途 10 GiB の空き容量が必要です。

1. [最新リリース](https://github.com/NarYuki/PS4-EDK2/releases/latest)から、**42EDK II** の `.pkg`（ファームウェア同梱）、ドライバパッケージ（`PS4-Windows-Drivers.zip` か `PS4-Windows-Drivers-CKS.zip`）、`42EDK2-Dashboard.exe` をダウンロードします。
2. GoldHEN の **Package Installer** で `.pkg` をインストールし、**BinLoader**（ポート 9090）を有効にします。
3. **42EDK II** を開き、「ディスク」から仮想ディスクを作成します。
4. [Windows インストールガイド](windows-install.md)に沿って USB メモリを準備し、Windows を入れ、ダッシュボードでドライバをセットアップします。

署名方式は、テスト署名版（Secure Boot オフ、手順が簡単）か CKS 版（Secure Boot オン）から選びます。
現状では CKS 版の使用は 99% おすすめできません（テスト段階で、非常に不安定であり、Windows を破壊する可能性があります）。テストモードを拒否するアンチチート付きのゲームを使う場合だけ検討してください。
GPU アクセラレーションはインストール直後は無効です。`ps4gpu\set-stage.cmd 8` で有効にします（再起動 2 回、ガイド参照）。

UEFI の設定画面を開くには、42EDK II で「起動」を選び、ロゴの表示中に **F2**、**Esc**、**↓** のいずれかを押します。

## 対応機能

| 項目 | 対応内容 |
| --- | --- |
| 通信 | 有線 LAN。Wi-Fi（WPA2・OWE）と Bluetooth のドライバも配布 ZIP にありますが、現状不安定なため非推奨です（有線 LAN を使ってください） |
| グラフィックス | [ps4gpu](../../windows/ps4gpu/README.md)（配布 ZIP に同梱）で Direct3D 9/11/12、Vulkan、OpenGL、H.264 デコード。入れない場合はファームウェアのフレームバッファで表示 |
| 周辺機器 | HDMI 映像・音声出力、USB キーボード・マウス・ストレージ |
| ファームウェア | 仮想 NVMe ディスク、ファン制御、fTPM 2.0、Secure Boot |

初期型 PS4 と PS4 Pro は未検証です。お試しの際は、型番（CUH-xxxx）、システムソフトウェアのバージョン、最後に表示された画面を[動作報告フォーム](https://github.com/NarYuki/PS4-EDK2/issues/new?template=hardware-report.yml)からお知らせください。

## アプリとファームウェアの更新

42EDK II は起動時に更新を確認します。アプリ本体は PS4 のシステム画面、ファームウェアはアプリ内の画面で個別に承認するとダウンロードが始まります。

- **アプリ本体** — 「設定」→「情報」→「42EDK II」から再確認できます。更新後はアプリを開き直してください。
- **ファームウェア** — 「ネットワークから更新」で再確認できます。別途インストールしたファームウェアが同梱版より優先されます。
- **USB** — [ps4-uefi.bin](https://github.com/NarYuki/PS4-EDK2/releases/latest/download/ps4-uefi.bin) を USB メモリの `4edk2/ps4-uefi.bin` に保存し、「USB から更新」を選びます。

## ソースコードとライセンス

[ビルドガイド（英語）](../build.md)にリポジトリの構成と Linux でのビルド手順をまとめています。
各コンポーネントの[ライセンス](../../THIRD-PARTY.md)と[クレジット](../../README.md#credits)もご覧ください。
