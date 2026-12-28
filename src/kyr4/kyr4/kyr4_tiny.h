// SPDX-License-Identifier: Apache-2.0
#ifndef KYR4_TINY_H
#define KYR4_TINY_H

// Koyori-TTS Pico synthesis core, a portable C port of
// koyori-tts-pico-for-arduino (ksasao) — the int16 network + log-domain
// cosine-transform pulse vocoder at 8 kHz, verified bit-exact against the
// reference on the host.  See docs/ for the verification flow.
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 1回の発話で扱える音素の数 (休止を含む)。
#ifndef KYR4_TINY_MAX_PHONES
#define KYR4_TINY_MAX_PHONES 128
#endif

// 出力スケール: PWM 0..250 (無音=125) を int16 に伸ばす係数
#ifndef KYR4_TINY_OUT_SCALE
#define KYR4_TINY_OUT_SCALE 260
#endif

// 状態を初期化する (起動後に 1 回)
void kyr4_tiny_init(void);

// 文を解析して合成を準備する。読めない文字・長すぎのときは false
bool kyr4_tiny_prepare(const char *text);

// 16 kHz の PCM を最大 max 個取り出す。戻り値は書いた個数 (0 = 終了)。
// 必要に応じて次のフレームをその場で合成する (計算が間に合わなければ
// 呼び出し側がブロックする 8 kHz 2 倍の出力)。
int kyr4_tiny_read(int16_t *dst, int max);

#ifdef __cplusplus
}
#endif
#endif
