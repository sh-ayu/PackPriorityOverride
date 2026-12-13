# PackPriorityOverride

Minecraft 統合版で、自分のリソースパックをワールドやサーバーごとに並べ替える LeviLamina クライアント MOD です。Windows x64、Minecraft 1.26.60.05、LeviLamina 26.60.7 で動作を確認しています。

## 導入と使い方

1. [ベータ版をダウンロード](https://github.com/sh-ayu/PackPriorityOverride/releases/tag/v0.3.0-beta.1)し、ゲームを終了して ZIP 内の PackPriorityOverride フォルダーをインスタンスの mods に展開します。
2. mods/PackPriorityOverride/packs/ に .mcpack、.zip または展開済みパックを入れ、ゲームを起動します。パックは付属しません。
3. ワールド内で `/ppo menu` を実行します。行をドラッグして並べ替え、ボタンで有効・無効を変更します。上ほど優先され、変更は次回参加時に反映されます。

`/ppo list` で一覧、`/ppo status` で状態を確認できます。設定は MOD 内の `config/config.json` に保存されます。[設定例](config.sample.json) の packs と servers は自分のファイル名と接続先に置き換えてください。

## JavaUI との併用

[JavaUI](https://github.com/sh-ayu/JavaUI) は任意です。統合版のグローバルリソースで有効にしたパックは PPO で無効でもゲーム側の順序で残ります。完全に外す場合はグローバル側でも無効にしてください。サーバーと画像が競合する場合は既定でサーバー UI を優先します。

## 実験機能と復旧

プレイ中の強制再読み込みは既定で無効です。試す場合は hotReload.diagComposeTrace を true にして再起動してください。診断ログも増えます。JavaUI の「完了」からの即時反映には hotReload.allowExternalRestack も true にします。外部からの依頼はローカルワールド限定です。

サーバー接続中に手動で強制再読み込みすると、サーバー独自の UI（HUD・メニューなど）が崩れる場合があります。通常は再参加で反映してください。表示が崩れたらワールドに入り直し、問題が続く場合はゲームを終了して設定の safeMode を true にすると PPO のフックを停止できます。

## 開発

Windows x64、xmake 3、Visual Studio C++ Build Tools、clang-cl を使用します。単体テストは `xmake f --with_mod=n -m release`、`xmake build ppo_tests`、`xmake run ppo_tests` の順に実行します。

DLL のビルドには LeviLamina v26.60.7 のソースと対応するクライアント DLL が必要です。Visual Studio の開発者用コマンドプロンプトで以下を実行します。SDK とゲーム本体は同梱していません。

```bat
dumpbin /exports path\to\LeviLamina.dll > sdk\exports.txt
python sdk\mkdef.py
lib /def:sdk\LeviLamina.def /machine:x64 /out:sdk\LeviLamina.lib
xmake f --with_mod=y --ll_src=path\to\LeviLamina -m release
xmake build PackPriorityOverride
```
