# 実機デリゲート経路のホスト再現テスト (host_repro)

`tests/host_test/harness.c` は basic_execute を**スタブ** (文を実行せず記録のみ) に置き換えているため、
委任 (delegate) 先で本物のインタプリタが動く実機の経路を検証できない。この再現テストは
**フォーク本物の `IchigoJam_BASIC/main.c` (basic_execute・screen・psg等すべて) + 本物の
`src/exec_compiler.h` + Thumb-1エミュレータ** を単一TUで組み合わせ、実機と同じ経路
(`exec` → `basic_execute("EXEC")` → `command_exec` → 生成コード → `ijc_delegate` → 本物の
`basic_execute`) を PC 上で実行する。

## 実績

- FOR文のループ変数ポインタがバイト加算 (`RAM_VAR + v`) になっていたバグを検出
  - 奇数インデックスの変数 (X=var[125] 等) で奇数アドレスになり、実機 Cortex-M0+ の
    非整列 STRH/LDRH で **HardFault → 画面ブラックアウト → ウォッチドッグ再起動** していた
  - harness スタブは RAM_VAR が int16* だったためこのバグを検出できなかった
- 迷路プログラム (IchigoJam公式サンプル) の EXEC 実行を壁描画〜START!表示まで検証

## ビルドと実行

```sh
cd tests/host_repro
gcc -O0 -g -w -std=gnu11 -funsigned-char -I ../.. -I platsrc -I ../../src \
    ijexec_test.c -o ijexec_test

※ -funsigned-char 必須: ARMのcharはunsigned、x86はsigned。
  (例: command_let(char token)のTOKEN_COMMA比較がsigned x86で必ず失敗する)
./ijexec_test
```

正常時: 壁 (CHR$(1)) の描画 → 迷路生成 (委任IF内GOTOでインタプリタへ引き継ぎ) →
`GSTART!TIME=` 表示 → `EXEC done: res=1 err=0` → `screen(0,0)=1 ... screen(29,21)=71 ('G')`。

迷路のゲーム部は INKEY 入力待ちで回るため、キー入力なしでは終わらない (タイムアウト併用可)。

## RUN/EXEC 画面比較 (入力待ちで終わらないゲームのデバッグ用)

待ちループで止まるゲームでも途中経過の画面を取得できる環境変数を用意している。

| 環境変数 | 意味 |
|---|---|
| `DUMP_AFTER=<秒>` | 指定秒後に SIGALRM で画面をダンプして終了 (RUN/EXEC 両方) |
| `EMU_MAX_INSN=<n>` | 生成コードを n 命令で穏便に停止してダンプ (EXEC のみ) |
| `SNAP=<n>` | WAIT 命令ごとに VRAM を stderr へダンプ (アニメーション比較用) |

例 (IchigoTrek 等の RUN と EXEC の画面差分抽出):

```sh
DUMP_AFTER=5 ./ijexec_test RUN  progs/game.txt > run.txt  2>/dev/null
DUMP_AFTER=5 ./ijexec_test EXEC progs/game.txt > exec.txt 2>/dev/null
diff run.txt exec.txt
```

※ホストの `videomode` 初期値は実機と同じ `VMODE_IJTEXT` に固定してあり、
`POKE #9xx` (VRAM直書き) も画面ダンプに反映される。`IJLIB_PUTSTRQ` も実機と同じ
`put_chr` 経路 (画面+UART) で出力される。

## platsrc/ について

フォークの main.c をホスト (x86-64 Linux) でビルドするためのプラットフォームスタブ群。
`screen_extra.h` がフォーク main.c の先頭で include される (pico-sdk 依存の置き換え)。
`exec_compiler.h` の `ijc_run()` は `IJC_HOST_RUN` マクロ経由でエミュレータに委譲される。

## 既知の制限

- エミュレータはコンパイラが発行する Thumb-1 命令サブセットのみ実装
- 生成コード内アドレスは32bitに切り詰められるため、`do_lib` 内でram相対へ復元している
  (FORPUSH の vp など。実機は32bitネイティブのため問題なし)
