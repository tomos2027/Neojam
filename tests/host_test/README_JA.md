# EXECコンパイラ ホスト検証ハーネス

`src/exec_compiler.h` が生成するThumb-1ネイティブコードを、PC上のエミュレータで
実行してインタプリタ意味論を検証するテストです。実機 (RP2040) がなくても回帰試験ができます。

## ビルドと実行

```sh
gcc -O1 -g -w -I../../src -I../../IchigoJam_BASIC harness.c -o harness
./harness
```

## 仕組み

- BASIC環境 (`list`/`var`/`_g`/`IJB_*`等) をスタブで再現し、`exec_compiler.h`をホスト向けに取り込む
- メモリ配置は実機 `IchigoJam_BASIC/ram.h` の仮想アドレスマップ準拠
  (#700 PCG / #800 VAR / #C00 VAR2 / #E00 LIST)。`PEEK(S)` が文字列リテラルの
  実体 (LIST上) を読める点も実機と同一意味論
- 生成されたThumb-1コードをエミュレータで実行 (命令はコンパイラが発行する範囲のみ実装)
- `blx r7` (ライブラリディスパッチ) はGOSUB/POPRET/FORPUSH等をエミュレータ内で代行し、
  それ以外は実物の`ijc_lib`を呼ぶ
- 各テストはBASICプログラムをコンパイル・実行し、変数の最終値を検証する
- 期待値は上流インタプリタ (ichigojam-firm console版) の実測値に合わせている
  (例: 同一行のIF真分支路の後はELSE以降も実行されない、など)

## デバッグ用環境変数

- `EMU_TRACE=1` / `EMU_TRACE_N=数` : 命令トレース
- `EMU_SP=1` : push/popトレース
