// TALK コマンド (Koyori-TTS音声合成)
// 合成コア: src/kyr4/kyr4_tiny.c — koyori-tts-pico-for-arduino (ksasao) のC移植
//   (Koyori-TTS-Device、Apache-2.0 / モデルは Koyori Model License 2.0)
//
// 構成 (1台構成、SOUNDと同じGP14 PWMから発話):
//   core0: command_talk — 文字列リテラルをIchigoJam内部コードからUTF-8かなへ変換し、
//          PLAY/BEEP停止→PWMをTTSモード(wrap=249/キャリア64kHz)へ切替→合成要求→
//          完了待ち (ESCで中断可) →PWMトーンモードへ復帰
//   core1: psg_audio_core1_entryの常駐ループが合成要求を処理し、16kHz PCMを
//          SPSCリングへ投入。PSGと同じアラームプールの16kHzタイマISRがリングを
//          消費して pwm_set_gpio_level(SOUND_PIN) へ出力 (Koyori picoファームと
//          同一方式: 250段階/64kHzキャリア/16kHz更新、無音=125)
//   kyr4の静的状態はcore1専用 (core0からは直接呼ばない) で単一スレッド化。
//
// 入力文法 (kyr4_tinyパーサ準拠): ひらがな/カタカナ (内部半角カナは自動変換)、
//   ローマ字、^=アクセント核、|/空白=アクセント句区切り、｡､/,.! =休止、
//   ?=疑問形、-=長音。漢字・数字は読めない。音素128個 (約60モーラ) まで。
#ifndef __TTS_H__
#define __TTS_H__
#include "all_includes.h"
#include "kyr4/kyr4_tiny.h"

// ---- 定数 ----
// TTS_PWM_TOP / TTS_SILENCE / TTS_SAMPLE_US は sound.h で定義 (wrap=249/キャリア64kHz)

// PCMリング: 16kHz 1サンプル=uint8 (PWMレベル0-249)。4096サンプル=256ms。
// 生産者: core1メインループ (kyr4_tiny_read) / 消費者: core1 16kHzタイマISR
#define TTS_RB_BITS 12
#define TTS_RB_SIZE (1u << TTS_RB_BITS)
#define TTS_RB_MASK (TTS_RB_SIZE - 1)
static volatile uint8_t tts_rb[TTS_RB_SIZE];
static volatile uint32_t tts_rb_w = 0, tts_rb_r = 0;

// core0→core1の要求 / core1→core0の状態
static volatile bool tts_active = false;     // TTS再生中 (PSG/トーン/PWMをTTSが占有)
static volatile bool tts_req = false;        // 合成要求あり
static volatile bool tts_abort = false;      // 中断要求 (ESC)
static volatile const char* tts_text = 0;    // UTF-8かな文字列 (tts_utf8を指す)
static volatile bool tts_synth_done = false; // core1が合成を終了 (正常/中断/エラー)
static volatile bool tts_err = false;        // core1→core0: prepare失敗 (読めない文字等)

static repeating_timer_t tts_play_timer;
static bool tts_timer_started = false;
static volatile bool tts_timer_ok = false; // 16kHzタイマの登録成功 (core1が起動時に設定)

// 文字列バッファ (TALKは完了までブロックするため単一バッファで安全)
#define TTS_TEXT_MAX 255  // 入力 (内部コード) バイト上限
#define TTS_UTF8_MAX 768  // 変換後 (UTF-8) バイト上限
static char tts_utf8[TTS_UTF8_MAX];

// フェードの1段階あたりの時間 (µs)。無音レベル125段階 × 125µs ≒ 15.6ms
#define TTS_FADE_STEP_US 125

// ---- 定形文プリセット (移植元 Koyori-TTS-Device pico/main.c のpresetsと同一文) ----
// TALK 1 .. TALK 10 で参照 (1起点)。UTF-8のままkyr4へ渡すため変換不要。
// ---- tts_presets 開始 (ホストテスト抽出用) ----
#define TTS_PRESET_COUNT 10
static const char* const tts_presets[TTS_PRESET_COUNT] = {
    "こんにちわ、こより|ぴ↓こです。",
    "あお↓い|う↓みを、ゆっく↓り|ながめ↓ていました。",
    "あした、あ↓めが|ふ↓るの？",
    "きょ↓ーは、い↓い|て↓んきですね。",
    "く↓つしたと、しんぶ↓んし。",
    "ふぁ↓イルを、ひ↓らけません。",
    "わたしの|こ↓えわ、たったの|きゅ↓ーひゃく|きゅーじゅーろく|ば↓いとです。",
    "なんでも|き↓いてください、かん↓たんな|おはな↓しなら、い↓っぱい|できます。",
    "えーっと、う↓ーん。",
    "カタカナでも、よ↓めます。",
};
// ---- tts_presets 終了 ----

// ---- 音量スケーラ (ソフトリミッタ) ----
// kyr4出力はRMSがフルスケールの約13%に対しピークは±125に達する (実測) ため、
// 単純な増幅はピークでクリップする。そこで小振幅をブーストし、大きい振幅は
// 滑らかに圧縮する2分割リミッタとする。
// 実測 (6文・15万サンプル): RMS 16.3 → 29.5 (+5.1dB、約1.8倍の音量感)、
// 圧縮域はサンプルの約2%のみ。無音 (v=0) は厳密に0を返す (フェードと整合)。
// ---- tts_scale 開始 (ホストテスト抽出用) ----
#define TTS_CMP_GAIN 2   // ニー未満の小振幅ゲイン (整数)
#define TTS_CMP_KNEE 50  // 圧縮開始振幅 (0..124)
#define TTS_CMP_CEIL 124 // スケール後の最大振幅 (PWM 0..249、無音125の+側上限)

// kyr4サンプル (-125..+124) を音量スケーリングする (戻り値 -124..+124)
static int tts_scale(int v) {
    int a = v < 0 ? -v : v;
    int o;
    if (a < TTS_CMP_KNEE) {
        o = a * TTS_CMP_GAIN;
    } else {
        // ニー以上は直線圧縮: 最大振幅125がTTS_CMP_CEILに収まる
        // (ニーで100、125で124。傾き = 24/75)
        o = TTS_CMP_KNEE * TTS_CMP_GAIN
            + (a - TTS_CMP_KNEE) * (TTS_CMP_CEIL - TTS_CMP_KNEE * TTS_CMP_GAIN) / (125 - TTS_CMP_KNEE);
        if (o > TTS_CMP_CEIL) o = TTS_CMP_CEIL;
    }
    return v < 0 ? -o : o;
}
// ---- tts_scale 終了 ----

// ---- SPSCリング ----
static inline int tts_rb_put(uint8_t v) {
    if ((uint32_t)(tts_rb_w - tts_rb_r) >= TTS_RB_SIZE) return 0;
    tts_rb[tts_rb_w & TTS_RB_MASK] = v;
    __dmb(); // データ書込みをインデックス更新より前に見せる
    tts_rb_w++;
    return 1;
}
static inline int tts_rb_get(uint8_t* out) {
    uint32_t r = tts_rb_r;
    if (r == tts_rb_w) return 0;
    __dmb(); // 生産者インデックス→データの読出順序を保証
    *out = tts_rb[r & TTS_RB_MASK];
    __dmb();
    tts_rb_r = r + 1;
    return 1;
}

// ---- かな変換テーブル (生成スクリプト出力) ----
// 半角カナ (0xA1-0xDF) → UTF-8コードポイント (全角カナ・記号)。0=読めないためスキップ
static const uint16_t TTS_KANA_BASE[64] = {
    0x3002, 0x0000, 0x0000, 0x3001, 0x30FB, 0x30F2, 0x30A1, 0x30A3,
    0x30A5, 0x30A7, 0x30A9, 0x30E3, 0x30E5, 0x30E7, 0x30C3, 0x30FC,
    0x30A2, 0x30A4, 0x30A6, 0x30A8, 0x30AA, 0x30AB, 0x30AD, 0x30AF,
    0x30B1, 0x30B3, 0x30B5, 0x30B7, 0x30B9, 0x30BB, 0x30BD, 0x30BF,
    0x30C1, 0x30C4, 0x30C6, 0x30C8, 0x30CA, 0x30CB, 0x30CC, 0x30CD,
    0x30CE, 0x30CF, 0x30D2, 0x30D5, 0x30D8, 0x30DB, 0x30DE, 0x30DF,
    0x30E0, 0x30E1, 0x30E2, 0x30E4, 0x30E6, 0x30E8, 0x30E9, 0x30EA,
    0x30EB, 0x30EC, 0x30ED, 0x30EF, 0x30F3, 0x0000, 0x0000, 0x0000,
// A1=。 A4=、 A5=・ A6=ヲ A7=ァ A8=ィ A9=ゥ AA=ェ AB=ォ AC=ャ AD=ュ AE=ョ AF=ッ B0=ー B1=ア B2=イ B3=ウ B4=エ B5=オ B6=カ B7=キ B8=ク B9=ケ BA=コ BB=サ BC=シ BD=ス BE=セ BF=ソ C0=タ C1=チ C2=ツ C3=テ C4=ト C5=ナ C6=ニ C7=ヌ C8=ネ C9=ノ CA=ハ CB=ヒ CC=フ CD=ヘ CE=ホ CF=マ D0=ミ D1=ム D2=メ D3=モ D4=ヤ D5=ユ D6=ヨ D7=ラ D8=リ D9=ル DA=レ DB=ロ DC=ワ DD=ン
};
// 半角カナ+ﾞ(0xDE) → 濁音全角カナ
static const uint16_t TTS_KANA_VOICED[64] = {
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x30F4, 0x0000, 0x0000, 0x30AC, 0x30AE, 0x30B0,
    0x30B2, 0x30B4, 0x30B6, 0x30B8, 0x30BA, 0x30BC, 0x30BE, 0x30C0,
    0x30C2, 0x30C5, 0x30C7, 0x30C9, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x30D0, 0x30D3, 0x30D6, 0x30D9, 0x30DC, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
// B3=ヴ B6=ガ B7=ギ B8=グ B9=ゲ BA=ゴ BB=ザ BC=ジ BD=ズ BE=ゼ BF=ゾ C0=ダ C1=ヂ C2=ヅ C3=デ C4=ド CA=バ CB=ビ CC=ブ CD=ベ CE=ボ
};
// 半角カナ+ﾟ(0xDF) → 半濁音全角カナ
static const uint16_t TTS_KANA_SEMI[64] = {
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x30D1, 0x30D4, 0x30D7, 0x30DA, 0x30DD, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
// CA=パ CB=ピ CC=プ CD=ペ CE=ポ
};

// ---- かな変換 (内部コード→UTF-8、kyr4_tinyパーサ入力形式) ----
// ・0xA1-0xDF: 半角カナ。次バイトがﾞ/ﾟなら結合して濁音/半濁音へ。
//   ｡､は休止へ、ｰは長音へ、･はkyr4が句区切りに解釈する0x30FBへ、｢｣はスキップ
// ・ASCII (0x00-0x7F): そのまま (^=アクセント、|=区切り、ローマ字、空白、,.!?)
// ・0x80-0xA0 / 0xE0-0xFF: UTF-8バイトの素通し
//   (LOAD時にUTF-8のまま残った文字。↓=E2 86 93はkyr4がアクセント核へ変換)
// 戻り値: 変換後バイト数 (NUL終端含まず)。-1=バッファ不足
static int tts_kana_to_utf8(const uint8_t* src, int slen, char* dst, int dcap) {
    int w = 0;
    for (int i = 0; i < slen; i++) {
        uint8_t c = src[i];
        uint32_t cp = 0;
        if (c >= 0xA1 && c <= 0xDF) {
            const uint16_t* tbl = TTS_KANA_BASE;
            if (i + 1 < slen && src[i + 1] == 0xDE) {
                cp = TTS_KANA_VOICED[c - 0xA1];
                if (cp) i++; // ﾞを消費
                else cp = tbl[c - 0xA1];
            } else if (i + 1 < slen && src[i + 1] == 0xDF) {
                cp = TTS_KANA_SEMI[c - 0xA1];
                if (cp) i++; // ﾟを消費
                else cp = tbl[c - 0xA1];
            } else {
                cp = tbl[c - 0xA1];
            }
            if (!cp) continue; // ｢｣等の読めない文字はスキップ
        } else {
            // ASCII / UTF-8バイト (0x80-0xA0=継続、0xE0-0xFF=リード) はそのまま
            if (w + 1 > dcap) return -1;
            dst[w++] = (char)c;
            continue;
        }
        if (cp < 0x80) {
            if (w + 1 > dcap) return -1;
            dst[w++] = (char)cp;
        } else { // 3バイトUTF-8 (全角カナ・記号はすべて U+3000-30FF)
            if (w + 3 > dcap) return -1;
            dst[w++] = (char)(0xE0 | (cp >> 12));
            dst[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            dst[w++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    if (w + 1 > dcap) return -1;
    dst[w] = 0;
    return w;
}

// ---- エンジン (core1側) ----
// TTSがPWM/SOUNDを占有中か (sound.hの各ISR・set_tone・reconfigから参照)
static bool tts_busy(void) {
    return tts_active;
}

// 16kHz再生タイマISR (core1アラームプール、PSGと同じ最優先)
static bool __not_in_flash_func(tts_timer_callback)(repeating_timer_t* rt) {
    (void)rt;
    if (!tts_active) return true;
    uint8_t v;
    uint level = tts_rb_get(&v) ? (uint)v : TTS_SILENCE;
    pwm_set_gpio_level(SOUND_PIN, level);
    return true;
}

// psg_audio_core1_entryから1回だけ呼ぶ (16kHzタイマ登録 + kyr4初期化)
static void tts_core1_init(alarm_pool_t* pool) {
    if (pool && !tts_timer_started) {
        tts_timer_started = true;
        // 登録失敗 (プール満杯等) は tts_timer_ok で検出し、TALK実行時にエラーへ
        tts_timer_ok = alarm_pool_add_repeating_timer_us(pool, -TTS_SAMPLE_US,
            tts_timer_callback, NULL, &tts_play_timer);
    }
    kyr4_tiny_init();
}

// psg_audio_core1_entryの常駐ループから毎回呼ぶ (合成要求の処理)
static void tts_core1_poll(void) {
    if (!tts_req) return;
    tts_req = false; // kyr4の静的状態はcore1専用のため、ここで要求を確定させる
    __dmb();
    bool ok = kyr4_tiny_prepare((const char*)tts_text);
    if (!ok) {
        __dmb();
        tts_err = true;
        tts_synth_done = true; // 読めない文字/長すぎ → エラー完了
        return;
    }
    static int16_t buf[256]; // core1スタック (SCRATCH_X 4KB) を圧迫しないよう静的に
    for (;;) {
        if (tts_abort) break;
        int got = kyr4_tiny_read(buf, 256);
        if (got <= 0) break;
        for (int i = 0; i < got; i++) {
            int v = tts_scale(buf[i]) + TTS_SILENCE; // OUT_SCALE=1: -125..+124 → 音量スケール → 0..249
            if (v < 0) v = 0;
            if (v > TTS_PWM_TOP - 1) v = TTS_PWM_TOP - 1;
            if (!tts_rb_put((uint8_t)v)) {
                // リング満杯: 再生ISRの消費を待つ (合成xRTは1未満で必ず空く)
                while ((uint32_t)(tts_rb_w - tts_rb_r) >= TTS_RB_SIZE && !tts_abort)
                    tight_loop_contents();
                if (tts_abort) break;
                if (!tts_rb_put((uint8_t)v)) break; // 念のため (起きない)
            }
        }
    }
    __dmb();
    tts_synth_done = true;
}

// ---- PWMモード切替 (core0側) ----
// TTSモードへ: 多声PLAY/BEEP停止 → wrap=249 / キャリア64kHz / 無音レベル
static void tts_pwm_begin(void) {
    _g.psgmml = NULL; // MML停止
    _g.psgtone = 0;
    for (int ch = 0; ch < 3; ch++) {
        mml_ch[ch].mml = NULL;
        mml_ch[ch].tone = 0;
        mml_ch[ch].len = 0;
        if (sound_multi_mode) psg_emu_set_volume(ch, 0);
    }
    if (sound_multi_mode) sound_set_multi_mode(false, false); // PWMトーンモードへ復帰
    prev_tone = 0;
    pwm_set_enabled(slice_num, false);
    pwm_set_clkdiv(slice_num, (float)clock_get_hz(clk_sys) / 16000000.0f);
    pwm_set_wrap(slice_num, TTS_PWM_TOP - 1);
    pwm_set_counter(slice_num, 0);
    // 初期レベルは0: 直前のトーンモードIdle (level 0 = 0V) と連続し段差を出さない。
    // 無音レベル (125) へはcommand_talkのフェードインでランプアップする
    pwm_set_gpio_level(SOUND_PIN, 0);
    pwm_set_enabled(slice_num, true);
}

// トーンモードへ復帰 (tts_active=falseの前に行い、ISRレベル書込の混線を防ぐ)
static void tts_pwm_end(void) {
    pwm_set_enabled(slice_num, false); // 切替中は出力停止 (ISR書込を無効化)
    pwm_set_clkdiv(slice_num, PWM_CLKDIV_MHZ());
    pwm_set_wrap(slice_num, 0);
    pwm_set_counter(slice_num, 0);
    pwm_set_gpio_level(SOUND_PIN, 0);
    prev_tone = 0; // 次のset_tone()で再設定させる
    pwm_set_enabled(slice_num, true);
    tts_active = false;
}

// ---- コマンド ----
// TALK "かな文"  /  TALK 式  (式=1..TTS_PRESET_COUNT: 定形文プリセット、移植元と同一文)
S_INLINE void command_talk() {
    Token t; Token_get(t);
    const char* text;
    if (t.code == TOKEN_STRING) {
        // 文字列リテラル: 内部コード → UTF-8かなへ変換して発話
        char* s = token_skipstr(); // 閉じ'"'まで (NUL終端なし)
        int slen = 0;
        while (s[slen] && s[slen] != '"') slen++;
        if (slen > TTS_TEXT_MAX) {
            put_str("Too long\n");
            token_end();
            IJB_ERR_CHK();
            return;
        }
        int ulen = tts_kana_to_utf8((const uint8_t*)s, slen, tts_utf8, TTS_UTF8_MAX - 1);
        token_end(); // 文末チェック (引数は文字列リテラル1個のみ)
        IJB_ERR_CHK();
        if (ulen < 0) {
            put_str("Too long\n");
            return;
        }
        if (ulen == 0) return; // 空文字列は無音で即復帰
        text = tts_utf8;
    } else if (t.code == TOKEN_NULL || t.code == TOKEN_ELSE) {
        command_error(ERR_SYNTAX_ERROR); // 引数なし (TALK のみ / TALK:)
        return;
    } else {
        // 数値式: プリセット文の番号 (1..TTS_PRESET_COUNT、1起点)
        // TALK 1 / TALK I (FORループ) / TALK RND(10)+1 等が使える
        token_back();
        int idx = token_expression();
        token_end();
        IJB_ERR_CHK();
        if (idx < 1 || idx > TTS_PRESET_COUNT) {
            put_str("TTS error\n"); // 範囲外の番号
            return;
        }
        text = tts_presets[idx - 1]; // UTF-8のままkyr4へ渡す (変換不要)
    }

    // 16kHz再生タイマが登録されていない場合 (起動時のプール登録失敗) は
    // 合成しても再生されず完了待ちが永久に止まるため、ここで即エラーにする
    if (!tts_timer_ok) {
        put_str("TTS error\n");
        return;
    }

    // 念のため前回の後始末を待つ (TALKは完了までブロックするため通常即抜ける)
    while (tts_active) tight_loop_contents();

    // PWMをTTSモードへ切替 (初期レベル0 = 直前の0Vと連続)
    tts_pwm_begin();
    // リング初期化 (この時点では誰も触っていない: 前回中断時の残りを破棄)
    tts_rb_w = 0;
    tts_rb_r = 0;
    __dmb();

    // 合成要求 (フェードイン中にcore1が合成を進める)
    tts_synth_done = false;
    tts_abort = false;
    tts_err = false;
    tts_text = text; // リテラル変換後のRAMバッファ or プリセット (flash)
    __dmb();
    tts_req = true;

    // フェードイン: 0 → 無音レベルへランプ (DC段差によるプツ音の防止)。
    // この間 tts_active=false のため再生ISRは書込まず、core0のランプが単独でPWMを制御
    // (set_tone/PSGコールバックは不活性: prev_tone==psgtone==0、sound_multi_mode==0)
    for (int lv = 0; lv < TTS_SILENCE; lv++) {
        pwm_set_gpio_level(SOUND_PIN, lv);
        busy_wait_us_32(TTS_FADE_STEP_US);
    }
    __dmb();
    tts_active = true; // ここからISRがリングを消費 (発話開始サンプル≈無音125と連続)

    // 完了待ち: 合成完了かつリング排出済み。ESCで中断
    uint64_t last_pump = time_us_64() - 1000;
    for (;;) {
        if (tts_synth_done && tts_rb_r == tts_rb_w) break;
        if (time_us_64() - last_pump >= 1000) {
            last_pump = time_us_64();
            usb_pump(); // WAIT中と同様、ESC検出のためにUSB処理をポンプ
        }
        if (stopExecute()) {
            // 中断: core1へ中止要求 → 合成完了 (中断) を待つ → リング破棄
            tts_abort = true;
            __dmb();
            uint64_t t0 = time_us_64();
            while (!tts_synth_done && time_us_64() - t0 < 1000000) // 1s保険
                tight_loop_contents();
            break;
        }
        tight_loop_contents();
    }

    // フェードアウト: ISR書込みを止め、実際の出力レベル → 0 へランプしてからモード復帰。
    // (ESC中断時もこの経路で滑らかに音を切る。トーンモードIdleのlevel 0と連続し段差なし)
    tts_active = false;
    __dmb();
    int cur = pwm_hw->slice[slice_num].cc & 0xFFFF; // 最後に書込まれたPWMレベル (GP14=chA)
    if (cur > TTS_PWM_TOP - 1) cur = TTS_PWM_TOP - 1;
    while (cur > 0) {
        cur--;
        pwm_set_gpio_level(SOUND_PIN, cur);
        busy_wait_us_32(TTS_FADE_STEP_US);
    }
    tts_pwm_end();
    if (tts_err) {
        put_str("TTS error\n"); // 読めない文字 (漢字・数字等) または音素上限超過
    }
}

#endif
