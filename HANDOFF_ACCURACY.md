# HANDOFF — IR Fit Reverb 変換精度（Ambient / Room）改善

公開版 /Users/kazufumi/Developer/IRFitReverb は編集しない。この作業の引き継ぎと決定事項はこのファイルに書く。

## 現在地
- 最終更新：2026-12-09
- 場所：/Users/kazufumi/Developer/_core_work/IRFitReverb（git worktree、branch feature/tail-hd）。**未コミット**
- バージョン：CMake VERSION 1.0.3（CMakeLists.txt 2か所、test/CMakeLists.txt 2か所）。+0.0.1 済み
- ビルド：テスト（IRFitTest）のみ Release でビルド・実行済み。プラグイン本体のビルド・インストールはしていない
- auval、DAW 試聴、Windows：未確認

## 分かったこと（原因）
- 「product（製品の再生）が result（変換器の採点）より 2 以上悪い」16本は、全部 4ch（トゥルーステレオ）IR だった。2ch の 23本は product = result
- 製品の再生（IRFitProcessor::renderWetIR）とフィット時のレンダーは同一：全パラメーター一致、スコアも一致（test の `pdiff` コマンドで確認。StudioK: どちらも 26.58〜26.60）
- 差の原因はテスト側：irfit_test の targetOf が 4ch ファイルを先頭2ch（LL, LR）だけで採点していた。変換器は prepareStereoIR で L = LL+RL、R = LR+RR に畳んだ IR にフィットしている
  - 例 StudioK の 125 Hz EDT：旧採点のターゲット 0.366 s、変換器のターゲット 0.269 s
- 変換はその IR だけからフィットする（Lab の closed loop も IR 自身と相手チャンネルだけ。ライブラリ近傍は使わない）ので leave-one-out は不要
- 修正前の基準値は、保存済みプリセットを正しいターゲットで採点し直したもの（`rescore`）。product = result になる

## 変更
- test/irfit_test.cpp
  - targetOf：変換器と同じ prepareStereoIR 経由でターゲットを作る（IRFIT_TARGET_OLD=1 で旧採点）
  - `pdiff <ir> <preset.xml>`：フィット時のレンダーと製品の再生を並べて比較
  - `rescore <list> <Converted フォルダー> <out.csv>`：保存済みモデルを変換し直さずに採点（product / product-old）
- Source/IRFitConvert.cpp（変換時だけ。製品の再生コードと共有 DSP は変更なし）
  - 早期タップの後に「decay-gn」段：rtM1..5（減衰の5点）と tEd1..5・tEdr（初期減衰）を、ポスト段込みで全スコアに対する Gauss-Newton で最大4回（良くなった時だけ採用）
  - GnP に文字列キーを追加（動的な ID 用）
  - 進捗の想定レンダー数 40 → 90
  - 環境変数：IRFIT_DGN=回数（0 で無効）、IRFIT_DGN_EDT=0 で tEd/tEdr を外す

## 結果（63本、product 中央値、正しいターゲット）
| タイプ | 修正前 | 1.0.3 |
|---|---|---|
| Hall | 6.59 | 6.24 |
| Plate | 5.65 | 5.11 |
| Chamber | 7.28 | 6.61 |
| Room | 7.20 | 5.80 |
| Ambient | 10.68 | 10.06 |
| Space | 8.61 | 7.63 |
| 全体 | 6.96 | 6.24 |
- 59/63 本が改善。悪化は LEX_LargePlate のみ（6.43→6.44、GN は改善時だけ採用なので前段のばらつき）
- 所要時間の中央値 224 s → 221 s（Lab 段の負荷差で相殺。decay-gn は約 +25〜50 レンダー）

## 既存の音への影響
- 製品の再生コードは変更なし。保存済みプリセット／セッションの音は変わらない（モデルはパラメーター値で保存されている）
- 変わるのは、1.0.3 で新しく変換したモデルだけ

## 次にやること
- DAW での試聴（新旧で変換した同じ IR の聴き比べ）
- 残る誤差：Ambient の env（約 2.8 dB）と NED、Room の EDT（約 7 %）
- プラグイン本体のビルド・auval

## 決定事項
| 日付 | 決定 | 理由 | 代替案と却下理由 |
|---|---|---|---|
| 2026-12-09 | テストの採点ターゲットは変換器と同じ prepareStereoIR 経由（4ch は畳む） | 製品はモノ（中央）インパルスで再生し、変換器もそれにフィット。旧採点は別のターゲット | 製品側を LL/LR に合わせる：再生の意味が変わるので却下 |
| 2026-12-09 | 変換の最後に減衰（rtM・tEd・tEdr）の Gauss-Newton を4回まで追加 | ルールは固定オクターブ群で補正し、実際の rtF 位置とずれる。63本で 59本改善 | 2回：改善が小さい（サブセットで 4回の方が Room/Ambient で良い） |

## 評価環境（一時フォルダー、消える可能性あり）
- /private/tmp/claude-501/s/127795814180/scratchpad/eval/base_rs（修正前を正しいターゲットで再採点）、eval/dgn4（1.0.3）、eval/run_new.sh（別プリセット先で63本）
