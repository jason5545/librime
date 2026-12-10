//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-08-07 GONG Chen <chen.sst@gmail.com>
//
#ifndef RIME_SCRIPT_TRANSLATOR_H_
#define RIME_SCRIPT_TRANSLATOR_H_

#include <rime/common.h>
#include <rime/translation.h>
#include <rime/translator.h>
#include <rime/algo/algebra.h>
#include <rime/gear/english_keylid.h>
#include <rime/gear/memory.h>
#include <rime/gear/translator_commons.h>

namespace rime {

class Code;
class Corrector;
struct DictEntry;
class Dictionary;
class EnglishJudge;
class EnglishLexicon;
class Poet;
class ScriptTranslation;
struct RawInputFormat;
struct SentenceCache;
class UserDictionary;
struct SyllableGraph;
class TypingStyleTracker;

// 蓬萊：同一段輸入兩種切法比整句分數時，換成另一種切法要多贏的分數（log 機率）。選字時吃幾個鍵
// （translator/extend_selection，docs/optimization.md 第 4 項第 6 條）用它；translator/split_penalty 可以改
constexpr double kSplitPenalty = 0.0;

class ScriptTranslator : public Translator,
                         public Memory,
                         public TranslatorOptions {
 public:
  ScriptTranslator(const Ticket& ticket);
  virtual ~ScriptTranslator();

  virtual an<Translation> Query(const string& input,
                                const Segment& segment) override;
  virtual bool Memorize(const CommitEntry& commit_entry) override;
  virtual bool ProcessSegmentOnCommit(CommitEntry& commit_entry,
                                      const Segment& seg) override;

  string FormatPreedit(const string& preedit);
  vector<string> Syllables(const Code& code) const;
  string Spell(const Code& code);
  string Reading(const Code& code);
  string GetPrecedingText(size_t start) const;
  bool UpdateElements(const CommitEntry& commit_entry);

  bool ConcatenatePhrases(CommitEntry& commit_entry,
                          const vector<an<Phrase>>& phrases);
  bool SaveCommitEntry(CommitEntry& commit_entry);

  // options
  int max_homophones() const { return max_homophones_; }
  int spelling_hints() const { return spelling_hints_; }
  bool always_show_comments() const { return always_show_comments_; }
  bool enable_word_completion() const { return enable_word_completion_; }
  int max_word_length() const { return max_word_length_; }
  int core_word_length() const;
  int max_user_phrase_syllables() const { return max_user_phrase_syllables_; }
  double split_penalty() const { return split_penalty_; }
  // 蓬萊：候選排序（docs/optimization.md 第 4 項第 1 條）
  int long_phrase_quota() const { return long_phrase_quota_; }
  int recent_phrase_max() const { return recent_phrase_max_; }
  int recent_phrase_window() const { return recent_phrase_window_; }
  // 蓬萊：整段剛好有一個詞時，短輸入也組整句（docs/optimization.md 第 4 項第 4 條 4D）
  int short_sentence_min() const { return short_sentence_min_; }
  int short_sentence_max() const { return short_sentence_max_; }
  double short_sentence_penalty() const { return short_sentence_penalty_; }
  int short_sentence_position() const { return short_sentence_position_; }
  bool short_sentence_full_spelling() const { return short_sentence_full_spelling_; }
  // 蓬萊：跨按鍵沿用的整句材料（script_translator.cc 的 SentenceCache）。帶上這次查詞用的詞典、學習紀錄，
  // 跟上次不同（讀音變體、隱藏詞清單、學習紀錄寫入）就整個清掉
  SentenceCache* sentence_cache(Dictionary* dict, UserDictionary* user_dict);
  // 蓬萊：打法模型（docs/optimization.md 第 6 項）。這次切音節要不要把罕用黏合音節（translator/glue_syllables）
  // 改成簡拼類型：打法是 full（只打完整、有聲調的注音）時不改，其他（unknown、abbrev、偵測關掉）照改。nullptr＝不改
  const hash_set<SyllableId>* glue_spellings();
  // 蓬萊：觸控（ScriptSyllabifier 讀 Context::touches）
  Context* input_context() const;
  // 打法偵測現在的狀態：off（translator/typing_style 是 off 或沒寫）、unknown、full、abbrev
  string typing_style() const;
  // 蓬萊：英文單字進整句
  const an<EnglishLexicon>& english_lexicon() const { return english_lexicon_; }
  int english_min_length() const { return english_min_length_; }
  double english_min_zipf() const { return english_min_zipf_; }
  int english_position() const { return english_position_; }
  int english_max_sentences() const { return english_max_sentences_; }
  // 蓬萊：容錯候選最多幾個（原本寫死 4；按鍵模型 translator/key_model/max_corrections）
  int max_corrections() const { return max_corrections_; }
  double english_weight() const { return english_weight_; }
  // 蓬萊：中英混輸的判斷（translator/english_judge）。有表時英文句和原本的第一候選都打分，
  // 英文句贏過第一候選 english_judge_tau × 英文段數以上才排第一；沒有表時照舊排在 english_position
  const an<EnglishJudge>& english_judge() const { return english_judge_; }
  double english_judge_tau() const { return english_judge_tau_; }
  int english_judge_learned() const { return english_judge_learned_; }
  bool english_letter_runs() const { return english_letter_runs_; }
  bool english_space() const { return english_space_; }
  // 後面緊接空白的單字表詞最短幾個字母（沒設時跟 english_min_length 一樣）
  int english_space_min_length() const {
    return english_space_min_length_ > 0 ? english_space_min_length_
                                         : english_min_length_;
  }
  // 單字表照這個長度載入：english_space 打開時取兩者較短的
  int english_lexicon_min_length() const {
    return english_space_ ? (std::min)(english_min_length_,
                                       english_space_min_length())
                          : english_min_length_;
  }
  int english_letter_trim() const { return english_letter_trim_; }
  double english_letter_penalty() const { return english_letter_penalty_; }
  int english_letter_position() const { return english_letter_position_; }
  // 沒意義的英文不出（0080）。english_letter_margin：單字表外的字母串整段當英文，按鍵層語言辨識跟最佳切法差這麼多
  // 以上的不當候選（要有 english_keylid 的表，沒有時不擋）。english_sentence_margin：沒排第一的字母串、按鍵層候選，
  // 整句權重比最通順的中文整句低「這麼多 × 英文段數」以上的不出。負的＝不擋
  double english_letter_margin() const { return english_letter_margin_; }
  double english_sentence_margin() const { return english_sentence_margin_; }
  // 中文那邊比幾個讀法：原本的第一候選＋前 english_judge_readings 個整句，取判斷分數最高的
  int english_judge_readings() const { return english_judge_readings_; }
  // 整段都是數字鍵時也試數字（退回按鍵原本的字）：至少 digit_min_length 鍵，比照字母串多扣 digit_penalty
  bool digit_runs() const { return digit_runs_; }
  int digit_min_length() const { return digit_min_length_; }
  double digit_penalty() const { return digit_penalty_; }
  // 按鍵層語言辨識（translator/english_keylid）：中文注音鍵模型對英文字母模型找出單字表以外的英文段，另外組成候選，
  // 排在第 english_keylid_position 個起、最多 english_keylid_max 個（原本前面的候選不動、不排第一）。要有判斷表才有作用
  const an<EnglishKeylid>& english_keylid() const { return english_keylid_; }
  const EnglishKeylid::Params& keylid_params() const { return keylid_params_; }
  int english_keylid_candidates() const { return english_keylid_candidates_; }
  int english_keylid_max() const { return english_keylid_max_; }
  // 數字串裡收了連著的聲調鍵（speller/digit_tones）：中文切不開整段，數字直接排第一
  bool HasDigitTonePair(const string& input) const;
  // 開頭是聲調鍵的數字（speller/digit_lead_tones）：出得了數字候選時，開頭聲調鍵那段 raw 加標籤給 abc_segmentor 看；
  // 收成一段之後只給數字候選
  bool DigitLeadReady() const;
  // 蓬萊：整句後面排幾個前段的詞（前端設的 property penglai_head_phrases，1–9；沒設是 0，不排）
  size_t HeadPhraseCount() const;
  // 蓬萊（0101）：讀音候選用：音節的讀音（詞典碼的字）、打完整是哪幾個鍵
  string SyllableText(SyllableId id);
  const string& NormalSpelling(SyllableId id);
  // 開頭是 translator/raw_lead_keys 裡的鍵（/，ㄥ 開頭的音節只有「鞥」）、第二鍵不是聲調鍵：
  // 組不成中文，只給按鍵原字（斜線指令 /loop）
  bool RawLead(const string& input) const;
  // 照字面的候選（開頭是聲調鍵的數字、raw_lead_keys）：整段就是一個候選，碼是空的
  an<Translation> TranslateLiteral(const string& type,
                                   const string& input,
                                   const Segment& segment,
                                   double weight = 0.0);
  // 英文字母的假音節（詞典裡「注音＋~」的音節，只能簡拼），拼成英文詞的碼；
  // 有字母找不到時回傳 false，code 不動（這個詞就不寫學習紀錄）
  bool EnglishCode(const string& word, Code* code);

 protected:
  // 蓬萊：詞典的變體表跟著方案選項切換（選項名稱＝變體名稱，都沒打開就用主表）
  void SelectDictionaryVariant();
  an<ScriptTranslation> NewTranslation(const string& input,
                                       size_t start,
                                       size_t end_of_input);
  UserDictionary* UserDictFor(const string& input);
  vector<string> variant_options_;  // 方案 switches 裡所有的選項名稱
  // 蓬萊：沒有學習紀錄的詞典詞（兩個字以上）刪除時改成隱藏（translator/dictionary_exclude_file）
  bool ExcludeOnDelete(const an<Phrase>& phrase) override;
  // 蓬萊：忘掉上一筆（translator/forget_last_code）
  struct Written {
    string text;
    Code code;
    bool whole;  // true：送出的整筆（送出次數 +1）；false：整句裡的詞（送出次數 +0）
  };
  struct Remembered {
    string text;  // 實際送出的文字
    vector<Written> written;
  };
  void WriteUserEntry(const DictEntry& entry, int commits);
  deque<Remembered>& forget_history();
  bool ForgetSelected(Context* ctx) const;
  void OnSelectForForget(Context* ctx);
  void OnCommitForForget(Context* ctx);
  void ForgetLast(Context* ctx);
  string forget_last_code_;
  int forget_last_history_ = 10;
  vector<Written> pending_;  // 這次送出寫進學習紀錄的
  connection forget_select_connection_;
  connection forget_commit_connection_;
  // 蓬萊：選字時引擎決定選到的詞吃幾個鍵（translator/extend_selection）。選到的詞最後一個字的讀音還能往後接
  // （簡拼的 ㄋ 跟 ㄋㄧ），就兩種吃法各算一次「這個詞＋剩下的最佳整句」，多吃的贏 split_penalty 以上才換。
  // 比引擎的 OnSelect 早跑（它照選到的候選切段落）。算過幾次、換了幾次記在 context 的 penglai_extend（測試看的）
  void OnSelectExtend(Context* ctx);
  bool extend_selection_ = false;
  double split_penalty_ = kSplitPenalty;
  int extend_evaluated_ = 0;
  int extend_taken_ = 0;
  connection extend_select_connection_;
  // 蓬萊：候選排序（docs/optimization.md 第 4 項第 1 條；0 都是照原版）。
  // long_phrase_quota：蓋不住整段的詞裡，三個音節以上的每種長度先出幾個，其餘排到二字、一字後面。
  // recent_phrase_max：學習紀錄裡最近打過的詞（兩個音節以上、蓋不住整段）最多幾個拉到整句、整段剛好的詞後面；
  // recent_phrase_window：「最近」是學習紀錄最近幾次送出以內（0＝不限，照最後一次打的先後挑）
  int long_phrase_quota_ = 0;
  int recent_phrase_max_ = 0;
  int recent_phrase_window_ = 0;
  // 蓬萊：整段剛好有一個詞時，短輸入也組整句（docs/optimization.md 第 4 項第 4 條 4D；short_sentence_max 是 0 時照原版）。
  // 音節最多的切法是 short_sentence_min 到 short_sentence_max 個音節時，照樣組整句，最好的一句跟整段剛好的詞
  // （本來的第一候選）比分數（ScoreSplit 同一套）：多贏 short_sentence_penalty 以上排第一，不然排第
  // short_sentence_position 個（0＝不出）。只留最好的一句。short_sentence_full_spelling 是 false 時，
  // 整段都是正常拼法（只打完整注音）的輸入不組
  int short_sentence_min_ = 3;
  int short_sentence_max_ = 0;
  double short_sentence_penalty_ = 0;
  int short_sentence_position_ = 2;
  bool short_sentence_full_spelling_ = false;
  // 蓬萊：打法模型（docs/optimization.md 第 6 項）。translator/typing_style：auto＝送出時數最近的音節
  // 有多少不帶聲調（只打第一個、完整不帶聲調、聲母＋聲調；英文、數字不算），判成 unknown／full／abbrev，
  // 存在使用者資料夾的 penglai_typing_style.txt（只有計數）；off＝不偵測，罕用黏合音節照改（跟沒有這個開關一樣）；
  // unknown／full／abbrev＝釘住狀態（測試用，不數也不寫檔）。狀態寫在 context 的 penglai_typing_style
  enum class TypingStyleMode { kOff, kAuto, kUnknown, kFull, kAbbrev };
  void OnCommitForTypingStyle(Context* ctx);
  void UpdateTypingStyleProperty();
  bool PrepareGlueSpellings();
  void ForEachNormalSpelling(const string& syllable,
                             const function<void(const string&)>& f) const;
  TypingStyleMode typing_style_mode_ = TypingStyleMode::kOff;
  vector<string> glue_syllables_;       // 罕用黏合音節（注音，跟詞典的碼一樣）
  // speller/algebra：算罕用黏合音節的正常拼法、讀音候選的完整拼法（用到才載入）
  an<Projection> speller_projection_;
  hash_map<SyllableId, string> normal_spellings_;
  bool glue_ready_ = false;
  hash_set<SyllableId> glue_spelling_ids_;  // 那些正常拼法在 prism 裡的編號
  an<TypingStyleTracker> typing_style_tracker_;
  connection typing_style_connection_;

  int max_homophones_ = 1;
  int spelling_hints_ = 0;
  int max_word_length_ = 0;
  int core_word_length_ = 0;
  bool always_show_comments_ = false;
  bool enable_correction_ = false;
  bool enable_word_completion_ = false;
  // Jason 原型：整句可用的學習紀錄最長音節數（原版寫死 5）
  int max_user_phrase_syllables_ = 5;
  // 蓬萊：英文單字進整句（translator/english_lexicon 沒設就不啟用）
  an<EnglishLexicon> english_lexicon_;
  int english_min_length_ = 4;
  double english_min_zipf_ = 3.0;
  int english_position_ = 2;
  int english_max_sentences_ = 2;
  int max_corrections_ = 4;
  double english_weight_ = 0.0;
  an<EnglishJudge> english_judge_;
  double english_judge_tau_ = 4.0;
  int english_judge_learned_ = 4;
  bool english_letter_runs_ = false;
  // 英文後面緊接的空白（一聲）算進英文那段，送出時留著空白
  bool english_space_ = false;
  int english_space_min_length_ = 0;
  int english_letter_trim_ = 2;
  double english_letter_penalty_ = 4.0;
  int english_letter_position_ = 6;
  double english_letter_margin_ = 12.0;
  double english_sentence_margin_ = 20.0;
  int english_judge_readings_ = 5;
  bool digit_runs_ = false;
  int digit_min_length_ = 2;
  double digit_penalty_ = 4.0;
  bool digit_tones_ = false;
  bool digit_lead_tones_ = false;
  string raw_lead_keys_;
  an<EnglishKeylid> english_keylid_;
  double english_keylid_switch_ = 4.0;
  int english_keylid_min_length_ = 2;
  double english_keylid_margin_ = 8.0;
  int english_keylid_beam_ = 64;
  EnglishKeylid::Params keylid_params_;
  int english_keylid_candidates_ = 8;
  int english_keylid_position_ = 6;
  int english_keylid_max_ = 4;
  string speller_finals_;
  bool english_letters_ready_ = false;
  vector<int32_t> english_letters_;  // a–z 的假音節；-1 表示詞典裡沒有
  // preedit_format for input after the caret (set on the context)
  an<RawInputFormat> raw_input_format_;
  the<SentenceCache> sentence_cache_;
  the<Corrector> corrector_;
  the<Poet> poet_;
  vector<an<Phrase>> queue_;
};

}  // namespace rime

#endif  // RIME_SCRIPT_TRANSLATOR_H_
