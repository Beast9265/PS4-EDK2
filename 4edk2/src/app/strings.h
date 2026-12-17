// 42EDK II - UI strings, English and Japanese.
// tools/mkfont.sh scans this file for the glyphs the bundled font needs.
#pragma once

namespace app {

enum Lang { LANG_JA, LANG_EN };
extern Lang gLang;

#define STRINGS(X) \
  X(S_CHECK, "Check for updates", "更新を確認") \
  X(S_CHECKING, "Checking for updates…", "更新を確認中…") \
  X(S_CHECK_ERR, "Could not check for updates.", "更新を確認できませんでした。") \
  X(S_CURRENT, "Already up to date.", "最新版です。") \
  X(S_LATER, "Later", "あとで") \
  X(S_FW_ASK, "Update firmware?", "ファームウェアを更新しますか？") \
  X(S_FW_BODY, "%s  ·  %.1f MiB. The installed firmware will be backed up.", "%s  ·  %.1f MiB。既存のファームウェアはバックアップします。") \
  X(S_APP_ASK, "Update 42EDK II?\nVersion  %s → %s\nRelease  %s", "42EDK II を更新しますか？\nバージョン　%s → %s\nリリース名　%s") \
  X(S_VERIFY, "Verifying…", "検証中…") \
  X(S_INSTALLING, "Installing…", "インストール中…") \
  X(S_CANCEL_UPDATE, "Cancel this download?", "ダウンロードをキャンセルしますか？") \
  X(S_CONTINUE, "Continue", "続ける") \
  X(S_CANCEL_PENDING, "Cancelling…", "キャンセル中…") \
  X(S_REOPEN, "Update ready. Close and reopen 42EDK II.", "更新を保存しました。42EDK II を終了して開き直してください。") \
  X(S_UPDATE_ERR, "Update failed. See Activity for details.", "更新できませんでした。アクティビティを確認してください。") \
  X(S_SUBTITLE,        "PS4 UEFI Manager",                     "PS4 UEFI マネージャー") \
  X(S_HOME,            "Home",                                 "ホーム") \
  X(S_FIRMWARE,        "Firmware",                             "ファームウェア") \
  X(S_DISKS,           "Disks",                                "ディスク") \
  X(S_SETTINGS,        "Settings",                             "設定") \
  X(S_ACTIVITY,        "Activity",                             "アクティビティ") \
  X(S_SELECT,          "Select",                               "選択") \
  X(S_BACK,            "Back",                                 "戻る") \
  X(S_SECTION,         "Section",                              "セクション") \
  X(S_CLOSE,           "Dismiss",                              "閉じる") \
  X(S_OPEN,            "Open",                                 "開く") \
  X(S_CHANGE,          "Change",                               "変更") \
  X(S_TOGGLE,          "Toggle",                               "切り替え") \
  X(S_CANCEL,          "Cancel",                               "キャンセル") \
  X(S_OK,              "OK",                                   "OK") \
  X(S_FREE,            "Free %s",                              "空き %s") \
  X(S_FREE_UNKNOWN,    "Free space unknown",                   "空き容量 不明") \
  X(S_BOOT_TITLE,      "Boot UEFI",                            "UEFI を起動") \
  X(S_BOOT_BUTTON,     "Boot",                                 "起動") \
  X(S_BOOT_NOFW,       "Install the firmware first",           "先にファームウェアをインストールしてください") \
  X(S_READY,           "Ready",                                "準備完了") \
  X(S_FW_OK,           "Firmware installed",                   "ファームウェア インストール済み") \
  X(S_FW_MISSING,      "Firmware missing",                     "ファームウェアなし") \
  X(S_QUICK,           "Quick actions",                        "クイック操作") \
  X(S_STATUS,          "Status",                               "状態") \
  X(S_USB_TITLE,       "Update from USB",                      "USB から更新") \
  X(S_USB_DESC,        "USB /4edk2/ · ps4-uefi.bin · phase4.bin (optional)", "USB /4edk2/ · ps4-uefi.bin · phase4.bin（任意）") \
  X(S_USB_SHORT,       "FAT32/exFAT stick, folder 4edk2",      "FAT32/exFAT の USB、4edk2 フォルダー") \
  X(S_NET_TITLE,       "Update from network",                  "ネットワークから更新") \
  X(S_NET_SHORT,       "Latest release from GitHub",           "GitHub から最新を取得") \
  X(S_CREATE_TILE,     "Create a disk",                        "ディスクを作成") \
  X(S_CREATE_SHORT,    "Virtual disk image", "仮想ディスクイメージ") \
  X(S_INSTALLED,       "Installed files",                      "インストール済みのファイル") \
  X(S_MISSING,         "Missing",                              "なし") \
  X(S_UPDATE,          "Update",                               "更新") \
  X(S_INSTALL,         "Install",                              "インストール") \
  X(S_DOWNLOAD,        "Download",                             "ダウンロード") \
  X(S_NEW_DISK,        "New disk image",                       "新しいディスクイメージ") \
  X(S_SIZE,            "Size",                                 "サイズ") \
  X(S_SIZE_DESC,       "Keep %d GiB free for PS4.", "PS4 用に %d GiB を確保します。") \
  X(S_CREATE,          "Create",                               "作成") \
  X(S_CREATE_DESC,     "Creates disk%d.img in /data/4edk2/img", "/data/4edk2/img に disk%d.img を作成します") \
  X(S_IMAGES,          "Disk images",                          "ディスクイメージ") \
  X(S_NO_IMAGES,       "No disk images", "ディスクイメージなし") \
  X(S_DELETE,          "Delete",                               "削除") \
  X(S_DELETE_Q,        "Delete %s?",                           "%s を削除しますか？") \
  X(S_DELETE_BODY,     "%s on /data. This cannot be undone.",  "/data 上の %s。この操作は元に戻せません。") \
  X(S_CREATE_Q,        "Create disk%d.img?",                   "disk%d.img を作成しますか？") \
  X(S_CREATE_BODY,     "%d GiB · Free space %lld GiB → %lld GiB", "%d GiB · 空き容量 %lld GiB → %lld GiB") \
  X(S_CREATE_UNK,      "A %d GiB disk image. Free space is UNKNOWN - check it first.", \
                       "%d GiB のディスクイメージ。空き容量が不明です。先に確認してください。") \
  X(S_CREATING,        "Creating disk%d.img",                  "disk%d.img を作成中") \
  X(S_CREATING_BODY,   "%lld / %d GiB  ·  %lld MiB/s  ·  about %ld min left", \
                       "%lld / %d GiB  ·  %lld MiB/s  ·  残り約 %ld 分") \
  X(S_FLUSHING,        "Flushing to the drive…",               "ドライブへ書き出し中…") \
  X(S_CANCEL_HINT,     "Press Circle to cancel",               "○ ボタンでキャンセル") \
  X(S_NOT_ENOUGH,      "Not enough free space",                "空き容量が足りません") \
  X(S_WORKING,         "Working…",                             "処理中…") \
  X(S_SENDING,         "Sending the loader…",                  "ローダーを送信中…") \
  X(S_COPYING,         "Copying from USB…",                    "USB からコピー中…") \
  X(S_DOWNLOADING,     "Downloading…",                         "ダウンロード中…") \
  X(S_DONE,            "Done",                                 "完了") \
  X(S_FAILED,          "Failed",                               "失敗しました") \
  X(S_CANCELLED,       "Cancelled",                            "キャンセルしました") \
  X(S_BOOT_SENT,       "Loader sent",                          "ローダーを送信しました") \
  X(S_BOOT_SECTION,    "Boot",                                 "ブート") \
  X(S_VRAM,            "GPU memory", "GPU メモリ") \
  X(S_VRAM_DESC,       "A fixed value in UEFI Setup takes priority.", "UEFI Setup で指定した固定値が優先されます。") \
  X(S_VRAM_USB,        "%s on the USB stick wins over this setting.", "USB の %s がこの設定より優先されます。") \
  X(S_VRAM_DEFAULT,    "not set: loader default", "未設定: ローダー既定値") \
  X(S_EARLYCON,        "Early boot diagnostics", "起動時の診断表示") \
  X(S_EARLYCON_DESC,   "Show colour bars and boot logs before UEFI starts.", "UEFI 起動前にカラーバーとログを表示します。") \
  X(S_DISPLAY,         "Display & controls",                   "表示と操作") \
  X(S_LANGUAGE,        "Language",                             "言語") \
  X(S_THEME,           "Theme",                                "テーマ") \
  X(S_DARK,            "Dark",                                 "ダーク") \
  X(S_LIGHT,           "Light",                                "ライト") \
  X(S_CONFIRM,         "Confirm button",                       "決定ボタン") \
  X(S_CROSS,           "× Cross",                              "× ボタン") \
  X(S_CIRCLE,          "○ Circle",                             "○ ボタン") \
  X(S_ABOUT,           "About",                                "情報") \
  X(S_VERSION,         "Version",                              "バージョン") \
  X(S_PATHS,           "Folders",                              "フォルダー") \
  X(S_PATHS_DESC,      "Firmware /data/ps4-uefi  ·  Disks /data/4edk2/img", "ファームウェア /data/ps4-uefi  ·  ディスク /data/4edk2/img") \
  X(S_INPUT,           "Input devices",                        "入力デバイス") \
  X(S_LOG_DESC,        "/data/4edk2/log.txt", "/data/4edk2/log.txt") \
  X(S_NO_LOG,          "No activity", "履歴なし") \
  X(S_IMAGES_N,        "%d disk image(s)",                     "ディスクイメージ %d 個") \
  X(S_VIEW,            "View",                                 "表示") \
  X(S_ON,              "On",                                   "オン") \
  X(S_OFF,             "Off",                                  "オフ") \
  X(S_NOTHING_CREATED, "Nothing created",                      "作成しませんでした")

enum Str {
#define X(id, en, ja) id,
  STRINGS(X)
#undef X
  S_COUNT
};

const char *T (Str s);

}  // namespace app
