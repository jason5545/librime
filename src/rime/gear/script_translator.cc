//
// Copyright RIME Developers
// Distributed under the BSD License
//
// Script translator
//
// 2011-07-10 GONG Chen <chen.sst@gmail.com>
//
#include <algorithm>
#include <cmath>
#include <boost/algorithm/string/join.hpp>
#include <boost/range/adaptor/reversed.hpp>
#include <rime/common.h>
#include <rime/composition.h>
#include <rime/candidate.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/language.h>
#include <fstream>
#include <rime/deployer.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <rime/switches.h>
#include <rime/translation.h>
#include <limits>
#include <mutex>
#include <sstream>
#include <optional>
#include <rime/menu.h>
#include <rime/algo/syllabifier.h>
#include <rime/dict/corrector.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/prism.h>
#include <rime/dict/table.h>
#include <rime/dict/user_dictionary.h>
#include <rime/gear/english_lexicon.h>
#include <rime/gear/poet.h>
#include <rime/gear/script_translator.h>
#include <rime/gear/script_translator_internal.h>
#include <rime/gear/translator_commons.h>

// static const char* quote_left = "\xef\xbc\x88";
// static const char* quote_right = "\xef\xbc\x89";

namespace rime {

// 蓬萊（speller/digit_lead_tones）：跟 abc_segmentor 同一個標籤
static const char kDigitLeadTag[] = "digit_lead";

// ScriptTranslator implementation

ScriptTranslator::ScriptTranslator(const Ticket& ticket)
    : Translator(ticket), Memory(ticket), TranslatorOptions(ticket) {
  sentence_cache_.reset(new SentenceCache);
  if (!engine_)
    return;
  if (Config* config = engine_->schema()->config()) {
    config->GetInt(name_space_ + "/spelling_hints", &spelling_hints_);
    config->GetInt(name_space_ + "/max_word_length", &max_word_length_);
    config->GetInt(name_space_ + "/core_word_length", &core_word_length_);
    config->GetBool(name_space_ + "/always_show_comments",
                    &always_show_comments_);
    config->GetBool(name_space_ + "/enable_correction", &enable_correction_);
    // 蓬萊：按鍵模型（translator/key_model/enable）也走容錯這條路，corrector 元件照設定建按鍵模型
    bool key_model = false;
    if (config->GetBool(name_space_ + "/key_model/enable", &key_model) &&
        key_model) {
      enable_correction_ = true;
      // 按鍵模型的容錯多，原本的 4 個常被整句用完（整句也算容錯候選）
      if (!config->GetInt(name_space_ + "/key_model/max_corrections",
                          &max_corrections_))
        max_corrections_ = 30;
    }
    if (!config->GetBool(name_space_ + "/enable_word_completion",
                         &enable_word_completion_)) {
      enable_word_completion_ = enable_completion_;
    }
    config->GetInt(name_space_ + "/max_homophones", &max_homophones_);
    config->GetInt(name_space_ + "/max_user_phrase_syllables",
                   &max_user_phrase_syllables_);
    // 蓬萊：英文單字進整句。輸入裡連續的小寫字母有一段是單字表裡的詞時，
    // 多組一句「前面照常組中文＋英文照字面＋後面照常組中文」，排在第 english_position 個候選
    string english_lexicon;
    if (config->GetString(name_space_ + "/english_lexicon", &english_lexicon) &&
        !english_lexicon.empty()) {
      config->GetInt(name_space_ + "/english_min_length", &english_min_length_);
      config->GetDouble(name_space_ + "/english_min_zipf", &english_min_zipf_);
      config->GetInt(name_space_ + "/english_position", &english_position_);
      config->GetInt(name_space_ + "/english_max_sentences",
                     &english_max_sentences_);
      config->GetDouble(name_space_ + "/english_weight", &english_weight_);
      // 英文後面緊接空白：空白在注音裡是一聲，原本英文那段後面只剩一個一聲、組不成句；打開時空白跟著英文
      config->GetBool(name_space_ + "/english_space", &english_space_);
      // 後面緊接空白的單字表詞最短幾個字母（AI、PR）；沒設（0）跟 english_min_length 一樣。單字表照兩者較短的載入，
      // 其他地方查單字表時另外擋 english_min_length
      config->GetInt(name_space_ + "/english_space_min_length",
                     &english_space_min_length_);
      english_lexicon_ = EnglishLexicon::Require(
          english_lexicon, english_lexicon_min_length(), english_min_zipf_);
      // 中英混輸的判斷：判斷表（tools/gen_judge.py）、τ、第一候選有學過幾字以上的詞就不換
      string english_judge;
      if (english_lexicon_ &&
          config->GetString(name_space_ + "/english_judge", &english_judge) &&
          !english_judge.empty()) {
        english_judge_ = EnglishLexicon::RequireJudge(english_judge);
      }
      config->GetDouble(name_space_ + "/english_judge_tau", &english_judge_tau_);
      config->GetInt(name_space_ + "/english_judge_learned",
                     &english_judge_learned_);
      // 單字表以外的連續字母串（頭尾各少 0–english_letter_trim 個字母）也當英文，只在有判斷表時
      config->GetBool(name_space_ + "/english_letter_runs",
                      &english_letter_runs_);
      config->GetInt(name_space_ + "/english_letter_trim",
                     &english_letter_trim_);
      config->GetDouble(name_space_ + "/english_letter_penalty",
                        &english_letter_penalty_);
      config->GetInt(name_space_ + "/english_letter_position",
                     &english_letter_position_);
      // 沒意義的英文不出：字母串的按鍵要像英文、沒排第一的整句不能比中文差太多（按鍵層的候選也看後者）
      config->GetDouble(name_space_ + "/english_letter_margin",
                        &english_letter_margin_);
      config->GetDouble(name_space_ + "/english_sentence_margin",
                        &english_sentence_margin_);
      config->GetInt(name_space_ + "/english_judge_readings",
                     &english_judge_readings_);
      // 整段都是數字鍵（大千的 0–9 是注音），中文組不通時退回成數字，只在有判斷表時
      config->GetBool(name_space_ + "/digit_runs", &digit_runs_);
      config->GetInt(name_space_ + "/digit_min_length", &digit_min_length_);
      config->GetDouble(name_space_ + "/digit_penalty", &digit_penalty_);
      // 數字串裡連著的聲調鍵（speller 收進來的，speller/digit_tones）
      config->GetBool("speller/digit_tones", &digit_tones_);
      // 開頭是聲調鍵的數字（speller/digit_lead_tones，abc_segmentor 收成一段）
      config->GetBool("speller/digit_lead_tones", &digit_lead_tones_);
      config->GetString("speller/finals", &speller_finals_);
      // 按鍵層語言辨識（tools/gen_keylid.py 產生的表）：單字表以外的英文段另外組成候選，
      // 排在第 english_keylid_position 個起，不排第一；只在有判斷表時
      string english_keylid;
      if (english_judge_ &&
          config->GetString(name_space_ + "/english_keylid", &english_keylid) &&
          !english_keylid.empty()) {
        english_keylid_ = EnglishLexicon::RequireKeylid(english_keylid);
      }
      config->GetDouble(name_space_ + "/english_keylid_switch",
                        &english_keylid_switch_);
      config->GetInt(name_space_ + "/english_keylid_min_length",
                     &english_keylid_min_length_);
      config->GetDouble(name_space_ + "/english_keylid_margin",
                        &english_keylid_margin_);
      config->GetInt(name_space_ + "/english_keylid_beam", &english_keylid_beam_);
      config->GetInt(name_space_ + "/english_keylid_candidates",
                     &english_keylid_candidates_);
      config->GetInt(name_space_ + "/english_keylid_position",
                     &english_keylid_position_);
      config->GetInt(name_space_ + "/english_keylid_max", &english_keylid_max_);
      keylid_params_.switch_penalty = english_keylid_switch_;
      keylid_params_.min_length = english_keylid_min_length_;
      keylid_params_.margin = english_keylid_margin_;
      keylid_params_.beam = english_keylid_beam_;
    }
    poet_.reset(new Poet(language(), config));
    // Jason 原型：學習紀錄排序公式、撤銷學習的時間窗
    auto& sc = UserDictionary::scoring();
    config->GetInt(name_space_ + "/revert_learning_seconds", &sc.revert_window);
    string mode;
    if (config->GetString(name_space_ + "/user_scoring/mode", &mode)) {
      sc.mode = (mode == "frequency") ? 1 : 0;
      config->GetDouble(name_space_ + "/user_scoring/recency", &sc.recency);
      config->GetDouble(name_space_ + "/user_scoring/unit", &sc.unit);
      config->GetDouble(name_space_ + "/user_scoring/prior_weight",
                        &sc.prior_weight);
      string prior_file;
      if (config->GetString(name_space_ + "/user_scoring/prior_file",
                            &prior_file) &&
          sc.prior.empty()) {
        path file = Service::instance().deployer().user_data_dir / prior_file;
        std::ifstream in(file.string());
        string word;
        double count;
        while (in >> word >> count) {
          sc.prior[word] = count;
        }
        LOG(INFO) << "user_scoring prior: " << sc.prior.size() << " entries from "
                  << file;
      }
      LOG(INFO) << "user_scoring mode=" << sc.mode << " recency=" << sc.recency
                << " unit=" << sc.unit << " prior_weight=" << sc.prior_weight;
    }
    // 蓬萊：開頭是這幾個鍵、後面不是聲調鍵時，整段照按鍵原字排第一（大千的 / 是 ㄥ，ㄥ 開頭的音節只有「鞥」，
    // 組不成中文；要的是斜線指令 /loop）。空字串＝關
    if (config->GetString(name_space_ + "/raw_lead_keys", &raw_lead_keys_) &&
        !raw_lead_keys_.empty())
      config->GetString("speller/finals", &speller_finals_);
    // 蓬萊：忘掉上一筆。輸入剛好是 forget_last_code 時第一候選是「〔忘掉：上一筆〕」，
    // 選它（空白鍵、Shift+1）或送出它（Return）就刪掉上一筆送出寫進的學習紀錄，不送出文字
    if (config->GetString(name_space_ + "/forget_last_code",
                          &forget_last_code_) &&
        !forget_last_code_.empty()) {
      config->GetInt(name_space_ + "/forget_last_history",
                     &forget_last_history_);
      Context* ctx = engine_->context();
      // 接在 Memory 之後：送出時先寫學習紀錄，再記下這一筆
      forget_commit_connection_ = ctx->commit_notifier().connect(
          [this](Context* ctx) { OnCommitForForget(ctx); });
      forget_select_connection_ = ctx->select_notifier().connect(
          [this](Context* ctx) { OnSelectForForget(ctx); });
    }
    // 蓬萊：候選排序（docs/optimization.md 第 4 項第 1 條）
    config->GetInt(name_space_ + "/long_phrase_quota", &long_phrase_quota_);
    config->GetInt(name_space_ + "/recent_phrase_max", &recent_phrase_max_);
    config->GetInt(name_space_ + "/recent_phrase_window",
                   &recent_phrase_window_);
    config->GetInt(name_space_ + "/short_sentence_min", &short_sentence_min_);
    config->GetInt(name_space_ + "/short_sentence_max", &short_sentence_max_);
    config->GetDouble(name_space_ + "/short_sentence_penalty",
                      &short_sentence_penalty_);
    config->GetInt(name_space_ + "/short_sentence_position",
                   &short_sentence_position_);
    config->GetBool(name_space_ + "/short_sentence_full_spelling",
                    &short_sentence_full_spelling_);
    // 蓬萊：打法模型（docs/optimization.md 第 6 項）：罕用黏合音節、打法偵測
    string style;
    config->GetString(name_space_ + "/typing_style", &style);
    typing_style_mode_ = style == "auto"      ? TypingStyleMode::kAuto
                         : style == "unknown" ? TypingStyleMode::kUnknown
                         : style == "full"    ? TypingStyleMode::kFull
                         : style == "abbrev"  ? TypingStyleMode::kAbbrev
                                              : TypingStyleMode::kOff;
    string glue;
    if (config->GetString(name_space_ + "/glue_syllables", &glue)) {
      std::istringstream in(glue);
      string syllable;
      while (in >> syllable)
        glue_syllables_.push_back(syllable);
    }
    if (!glue_syllables_.empty()) {
      auto projection = New<Projection>();
      if (projection->Load(config->GetList("speller/algebra")))
        speller_projection_ = projection;
    }
    if (typing_style_mode_ == TypingStyleMode::kAuto) {
      typing_style_tracker_ = TypingStyleTracker::Get(
          Service::instance().deployer().user_data_dir /
          "penglai_typing_style.txt");
      typing_style_connection_ = engine_->context()->commit_notifier().connect(
          [this](Context* ctx) { OnCommitForTypingStyle(ctx); });
    }
    UpdateTypingStyleProperty();
    // 蓬萊：選字時引擎決定選到的詞吃幾個鍵。要比引擎的 OnSelect（照選到的候選切段落）早跑，接在最前面
    config->GetBool(name_space_ + "/extend_selection", &extend_selection_);
    config->GetDouble(name_space_ + "/split_penalty", &split_penalty_);
    if (extend_selection_ && dict_) {
      extend_select_connection_ = engine_->context()->select_notifier().connect(
          [this](Context* ctx) { OnSelectExtend(ctx); },
          boost::signals2::at_front);
    }
    // 蓬萊：詞典的變體表（Dictionary::SelectVariant）跟著方案選項切換：方案 switches 裡有選項的名稱
    // 剛好是變體名稱（詞典檔的 weight@<名稱> 欄）時，那個選項打開就查那張表；都沒打開就是主表
    if (dict_) {
      Switches switches(config);
      switches.FindOption([this](Switches::SwitchOption option) {
        variant_options_.push_back(option.option_name);
        return Switches::kContinue;
      });
    }
  }
  if (enable_correction_) {
    if (auto* corrector = Corrector::Require("corrector")) {
      corrector_.reset(corrector->Create(ticket));
    }
  }
  // the main translator's preedit_format also applies to raw input left
  // uncovered (after the caret, or after a shorter candidate)
  if (name_space_ == "translator") {
    Config* config = engine_->schema()->config();
    auto projection = New<Projection>();
    if (config &&
        projection->Load(config->GetList(name_space_ + "/preedit_format"))) {
      raw_input_format_ = New<RawInputFormat>();
      raw_input_format_->projection = projection;
      raw_input_format_->delimiter = delimiters_.substr(0, 1);
      engine_->context()->set_raw_input_format(raw_input_format_);
    }
  }
}

ScriptTranslator::~ScriptTranslator() {
  typing_style_connection_.disconnect();
  extend_select_connection_.disconnect();
  forget_select_connection_.disconnect();
  forget_commit_connection_.disconnect();
  if (engine_ && raw_input_format_ &&
      engine_->context()->raw_input_format() == raw_input_format_) {
    engine_->context()->set_raw_input_format(nullptr);
  }
}

string ScriptTranslator::typing_style() const {
  switch (typing_style_mode_) {
    case TypingStyleMode::kOff:
      return "off";
    case TypingStyleMode::kUnknown:
      return "unknown";
    case TypingStyleMode::kFull:
      return "full";
    case TypingStyleMode::kAbbrev:
      return "abbrev";
    case TypingStyleMode::kAuto:
      break;
  }
  return typing_style_tracker_
             ? TypingStyleTracker::Name(typing_style_tracker_->state())
             : "unknown";
}

void ScriptTranslator::UpdateTypingStyleProperty() {
  if (typing_style_mode_ == TypingStyleMode::kOff)
    return;
  Context* ctx = engine_->context();
  string style = typing_style();
  if (ctx->get_property("penglai_typing_style") != style)
    ctx->set_property("penglai_typing_style", style);
}

bool ScriptTranslator::PrepareGlueSpellings() {
  if (glue_ready_)
    return true;
  if (!dict_ || !dict_->loaded() || !dict_->prism())
    return false;
  glue_ready_ = true;
  Prism& prism = *dict_->prism();
  // 每個音節照 speller/algebra 推一次，正常拼法（不是容錯）那個就是部署時方案檔的 4C 規則改的拼法
  for (const auto& syllable : glue_syllables_) {
    Script script;
    script.AddSyllable(syllable);
    if (speller_projection_)
      speller_projection_->Apply(&script);
    for (const auto& spelling : script) {
      for (const auto& s : spelling.second) {
        int id = -1;
        if (s.str == syllable && s.properties.type == kNormalSpelling &&
            !s.properties.is_correction && prism.GetValue(spelling.first, &id))
          glue_spelling_ids_.insert(id);
      }
    }
  }
  LOG(INFO) << "glue_syllables: " << glue_syllables_.size() << " syllables, "
            << glue_spelling_ids_.size() << " spellings.";
  return true;
}

const hash_set<SyllableId>* ScriptTranslator::glue_spellings() {
  if (glue_syllables_.empty())
    return nullptr;
  if (typing_style_mode_ == TypingStyleMode::kFull ||
      (typing_style_mode_ == TypingStyleMode::kAuto && typing_style_tracker_ &&
       typing_style_tracker_->state() == TypingStyleTracker::kFull))
    return nullptr;
  if (!PrepareGlueSpellings() || glue_spelling_ids_.empty())
    return nullptr;
  return &glue_spelling_ids_;
}

void ScriptTranslator::OnCommitForTypingStyle(Context* ctx) {
  if (!typing_style_tracker_)
    return;
  int normal = 0, other = 0;
  for (const auto& seg : ctx->composition()) {
    auto phrase = As<Phrase>(
        Candidate::GetGenuineCandidate(seg.GetSelectedCandidate()));
    if (!phrase)
      continue;
    if (auto syllabifier = As<ScriptSyllabifier>(phrase->syllabifier()))
      syllabifier->CountSpellingTypes(*phrase, &normal, &other);
  }
  if (normal + other == 0)
    return;
  typing_style_tracker_->Add(normal, other);
  UpdateTypingStyleProperty();
}

an<Translation> ScriptTranslator::Query(const string& input,
                                        const Segment& segment) {
  // 蓬萊：忘掉上一筆的指令碼可能不是合法的拼法（77 是兩個輕聲鍵，不會標成 abc），所以先檢查
  an<Translation> forget;
  if (!forget_last_code_.empty() && input == forget_last_code_ &&
      segment.start == 0 &&
      segment.end == engine_->context()->input().length()) {
    const auto& history = forget_history();
    string comment = history.empty()
                         ? string("〔沒有可忘掉的紀錄〕")
                         : "〔忘掉：" + history.back().text + "〕";
    // 候選文字是空的：真的送出也只送出空字串
    auto cand = New<SimpleCandidate>("forget_last", segment.start, segment.end,
                                     string(), comment);
    cand->set_quality(1000);
    forget = New<UniqueTranslation>(cand);
  }
  // 蓬萊：開頭是聲調鍵的數字（speller/digit_lead_tones）
  if (segment.start == 0 && DigitLeadReady()) {
    if (segment.HasTag("raw")) {
      // 開頭的聲調鍵單獨成一段：告訴 abc_segmentor 接著打數字鍵時可以收成一段（上游 reverse_lookup 也這樣改 prompt）
      bool tones = !input.empty();
      for (char c : input) {
        tones = tones && c >= '0' && c <= '9' &&
                speller_finals_.find(c) != string::npos;
      }
      if (tones)
        const_cast<Segment&>(segment).tags.insert(kDigitLeadTag);
    } else if (segment.HasTag(kDigitLeadTag)) {
      // abc_segmentor 收成一段的（只標 digit_lead，其他翻譯器不查）
      auto digits = TranslateDigitLead(input, segment);
      return forget ? forget + digits : digits;
    }
  }
  if (!dict_ || !dict_->loaded())
    return forget;
  if (!segment.HasAnyTagIn(tags_))
    return forget;
  // 蓬萊：開頭是 raw_lead_keys 的鍵（/）：組不成中文，只給按鍵原字
  if (segment.start == 0 && RawLead(input)) {
    auto raw = TranslateRawLead(input, segment);
    return forget ? forget + raw : raw;
  }

  FinishSession();
  RefreshBlacklist();
  SelectDictionaryVariant();

  bool enable_user_dict =
      user_dict_ && user_dict_->loaded() && !IsUserDictDisabledFor(input);

  size_t end_of_input = engine_->context()->input().length();
  // the translator should survive translations it creates
  auto result = New<ScriptTranslation>(
      this, corrector_.get(), poet_.get(), input, segment.start, end_of_input,
      max_sentences_, sentence_cutoff_threshold_);
  if (!result || !result->Evaluate(
                     dict_.get(), enable_user_dict ? user_dict_.get() : NULL)) {
    return forget;
  }
  an<Translation> deduped = New<DistinctTranslation>(result);
  if (contextual_suggestions_) {
    deduped = poet_->ContextualWeighted(deduped, input, segment.start, this);
  }
  // 蓬萊：整句後面排前段的詞（前端設了 penglai_head_phrases 才有）
  if (const size_t head = HeadPhraseCount()) {
    deduped = New<HeadTranslation>(deduped, result, head);
  }
  // 蓬萊：按鍵層語言辨識的候選排在第 english_keylid_position 個起（前文重排之後才插，前面的順序不變）
  if (!result->keylid_candidates().empty()) {
    deduped = New<KeylidTranslation>(
        deduped, result->keylid_candidates(), result->late_candidates(),
        english_judge_,
        static_cast<size_t>((std::max)(1, english_keylid_position_)),
        static_cast<size_t>(engine_->schema()->page_size()),
        static_cast<size_t>((std::max)(0, english_keylid_max_)));
  }
  if (forget)
    return forget + deduped;
  return deduped;
}

Context* ScriptTranslator::input_context() const {
  return engine_ ? engine_->context() : nullptr;
}

SentenceCache* ScriptTranslator::sentence_cache(Dictionary* dict,
                                               UserDictionary* user_dict) {
  SentenceCache::Key key;
  key.dict = dict;
  key.user_dict = user_dict;
  key.variant = dict ? dict->variant() : string();
  key.blacklist_version = blacklist_version();
  key.user_version = user_dict ? user_dict->data_version() : 0;
  key.glue = glue_spellings() != nullptr;
  if (!(key == sentence_cache_->key))
    sentence_cache_->Reset(key);
  return sentence_cache_.get();
}

void ScriptTranslator::SelectDictionaryVariant() {
  if (variant_options_.empty())
    return;
  Context* ctx = engine_->context();
  string variant;
  for (const auto& option : variant_options_) {
    if (ctx->get_option(option) && dict_->HasVariant(option)) {
      variant = option;
      break;
    }
  }
  dict_->SelectVariant(variant);
}

int ScriptTranslator::core_word_length() const {
  if (max_word_length_ <= 0) {
    return core_word_length_;
  }
  return (std::min)(core_word_length_, max_word_length_);
}

static bool exceed_upperlimit(int length, int upper_limit) {
  return upper_limit > 0 && length > upper_limit;
}

bool ScriptTranslator::SaveCommitEntry(CommitEntry& commit_entry) {
  if (exceed_upperlimit(commit_entry.Length(), max_word_length())) {
    UpdateElements(commit_entry);
  } else {
    commit_entry.Save();
  }
  return true;
}

bool ScriptTranslator::ConcatenatePhrases(CommitEntry& commit_entry,
                                          const vector<an<Phrase>>& phrases) {
  const int kCoreWordLength = core_word_length();
  const int n = phrases.size();
  for (int i = 0; i < n; ++i) {
    int cur_len = 0;
    int j = i;
    for (; j < n; ++j) {
      commit_entry.AppendPhrase(phrases.at(j));
      cur_len += phrases.at(j)->code().size();
      if (kCoreWordLength <= 0 || cur_len > kCoreWordLength) {
        break;
      }
      SaveCommitEntry(commit_entry);
    }
    if (kCoreWordLength > 0) {
      if (j == i) {
        SaveCommitEntry(commit_entry);
      }
      commit_entry.Clear();
    }
  }
  SaveCommitEntry(commit_entry);
  commit_entry.Clear();

  return true;
}

bool ScriptTranslator::ProcessSegmentOnCommit(CommitEntry& commit_entry,
                                              const Segment& seg) {
  auto phrase =
      As<Phrase>(Candidate::GetGenuineCandidate(seg.GetSelectedCandidate()));
  bool recognized = Language::intelligible(phrase, this);
  if (recognized) {
    queue_.push_back(phrase);
  }

  if (!recognized || seg.status >= Segment::kConfirmed) {
    ConcatenatePhrases(commit_entry, queue_);
    queue_.clear();
  }

  return true;
}

string ScriptTranslator::FormatPreedit(const string& preedit) {
  string result = preedit;
  preedit_formatter_.Apply(&result);
  return result;
}

string ScriptTranslator::Spell(const Code& code) {
  string result;
  vector<string> syllables;
  if (!dict_ || !dict_->Decode(code, &syllables) || syllables.empty())
    return result;
  result = boost::algorithm::join(syllables, string(1, delimiters_.at(0)));
  comment_formatter_.Apply(&result);
  return result;
}

// 蓬萊：詞典碼的讀音（音節之間空一格，不套 comment_format）。英文的假音節（ㄋ~）不寫：整句裡夾著英文時只寫中文那幾個
string ScriptTranslator::Reading(const Code& code) {
  vector<string> syllables;
  if (!dict_ || !dict_->Decode(code, &syllables) || syllables.empty())
    return string();
  syllables.erase(std::remove_if(syllables.begin(), syllables.end(),
                                 [](const string& s) {
                                   return s.find('~') != string::npos;
                                 }),
                  syllables.end());
  return boost::algorithm::join(syllables, " ");
}

string ScriptTranslator::GetPrecedingText(size_t start) const {
  if (!contextual_suggestions_)
    return string();
  if (start > 0)
    return engine_->context()->composition().GetTextBefore(start);
  const auto& history = engine_->context()->commit_history();
  if (!last_commit_as_context_)
    return history.latest_text();
  // 蓬萊：fluency_editor 用 Return 送出時，組字區尾巴的空段落會被記成文字是空字串的 raw，
  // 原版拿它當前文，每一筆新輸入開頭都沒有前文。跳過空的紀錄，接上一筆真的送出的文字
  for (auto it = history.rbegin(); it != history.rend(); ++it) {
    if (!it->text.empty())
      return it->text;
  }
  return string();
}

bool ScriptTranslator::UpdateElements(const CommitEntry& commit_entry) {
  // 蓬萊：帶著空白的英文（english_space）整句都不學，句子裡其他有碼的詞也不寫
  // （tailscale 空白組成 Tail＋scale 時，Tail 不該寫進學習紀錄）。Memorize、
  // 超過 max_word_length 的 SaveCommitEntry 都經過這裡；整句本身 Memorize 看到沒有碼的詞就不寫
  if (english_space_) {
    for (const DictEntry* e : commit_entry.elements) {
      if (e && e->code.empty() && !e->text.empty() && e->text.back() == ' ')
        return true;
    }
  }
  bool update_elements = false;
  // avoid updating single character entries within a phrase which is
  // composed with single characters only
  if (commit_entry.elements.size() > 1) {
    for (const DictEntry* e : commit_entry.elements) {
      if (e->code.size() > 1) {
        update_elements = true;
        break;
      }
    }
  }
  if (update_elements) {
    for (const DictEntry* e : commit_entry.elements) {
      // 蓬萊：沒有碼的英文詞（詞典裡沒有它的假音節）不寫
      if (e->code.empty())
        continue;
      WriteUserEntry(*e, 0);
    }
  }
  return true;
}

bool ScriptTranslator::ExcludeOnDelete(const an<Phrase>& phrase) {
  ExcludedWords* excluded = excluded_words();
  if (!excluded || !phrase || phrase->type() != "phrase")
    return false;
  const DictEntry& entry = phrase->entry();
  if (entry.commit_count > 0)
    return false;
  int length = 0;
  for (unsigned char c : entry.text)
    length += (c & 0xC0) != 0x80;
  if (length < dictionary_exclude_min_length())
    return false;
  if (!excluded->Add(entry.text))
    return false;
  LOG(INFO) << "dictionary_exclude_file: excluded '" << entry.text << "'.";
  return true;
}

bool ScriptTranslator::Memorize(const CommitEntry& commit_entry) {
  UpdateElements(commit_entry);
  // 蓬萊：有沒有碼的英文詞時，整句的碼少了那幾個字母，不寫整句
  for (const DictEntry* e : commit_entry.elements) {
    if (e && e->code.empty() && !e->text.empty())
      return true;
  }
  WriteUserEntry(commit_entry, 1);
  return true;
}

void ScriptTranslator::WriteUserEntry(const DictEntry& entry, int commits) {
  user_dict_->UpdateEntry(entry, commits);
  if (!forget_last_code_.empty())
    pending_.push_back({entry.text, entry.code, commits > 0});
}

deque<ScriptTranslator::Remembered>& ScriptTranslator::forget_history() {
  // 所有 session 共用（在 A 程式送出、到 B 程式忘掉也可以），照學習紀錄分開
  static map<string, deque<Remembered>> histories;
  return histories[user_dict_ ? user_dict_->name() : string()];
}

bool ScriptTranslator::ForgetSelected(Context* ctx) const {
  for (const auto& seg : ctx->composition()) {
    auto cand = Candidate::GetGenuineCandidate(seg.GetSelectedCandidate());
    if (cand && cand->type() == "forget_last")
      return true;
  }
  return false;
}

void ScriptTranslator::OnSelectExtend(Context* ctx) {
  Composition& comp = ctx->composition();
  if (comp.empty() || !dict_ || !dict_->loaded())
    return;
  Segment& seg = comp.back();
  auto cand = seg.GetSelectedCandidate();
  auto phrase = As<Phrase>(Candidate::GetGenuineCandidate(cand));
  if (!phrase || !Language::intelligible(phrase, this))
    return;
  const string& type = phrase->type();
  if (type != "phrase" && type != "user_phrase" && type != "sentence")
    return;
  const string& input = ctx->input();
  if (phrase->start() != seg.start || phrase->end() >= input.length())
    return;
  const string rest = input.substr(phrase->start());
  bool enable_user_dict =
      user_dict_ && user_dict_->loaded() && !IsUserDictDisabledFor(rest);
  auto translation = New<ScriptTranslation>(
      this, corrector_.get(), poet_.get(), rest, phrase->start(),
      input.length(), max_sentences_, sentence_cutoff_threshold_);
  bool evaluated = false;
  auto extended = translation->ExtendSelected(
      dict_.get(), enable_user_dict ? user_dict_.get() : nullptr, phrase,
      GetPrecedingText(seg.start), &evaluated);
  if (!evaluated)
    return;
  ++extend_evaluated_;
  seg.tags.insert(kCutHintTag);
  if (extended) {
    ++extend_taken_;
    // 濾鏡換過字形（臺灣字形）的照樣顯示、送出換過的字
    an<Candidate> replacement = extended;
    if (cand != phrase)
      replacement = New<ShadowCandidate>(extended, cand->type(), cand->text(),
                                         cand->comment());
    auto menu = New<Menu>();
    menu->AddTranslation(New<UniqueTranslation>(replacement));
    seg.menu = menu;
    seg.selected_index = 0;
    // 吃到段落後面（游標後）的鍵：段落跟著變長。組字區的輸入原本只到游標，先換成整段（原本的是它的前綴，
    // 不會丟掉任何段落），不然引擎接著重新組字時會把超出去的這段丟掉。原本的長度（length）不動，退格打開時照舊重新組字
    if (replacement->end() > seg.end) {
      if (comp.input().length() < replacement->end())
        comp.Reset(input);
      seg.end = replacement->end();
    }
  }
  ctx->set_property("penglai_extend", std::to_string(extend_evaluated_) + " " +
                                          std::to_string(extend_taken_));
}

void ScriptTranslator::OnSelectForForget(Context* ctx) {
  if (!ForgetSelected(ctx))
    return;
  ForgetLast(ctx);
  ctx->Clear();
}

void ScriptTranslator::OnCommitForForget(Context* ctx) {
  if (ForgetSelected(ctx)) {
    pending_.clear();
    ForgetLast(ctx);
    return;
  }
  if (pending_.empty())
    return;
  auto& history = forget_history();
  history.push_back({ctx->GetCommitText(), std::move(pending_)});
  pending_.clear();
  while (!history.empty() &&
         static_cast<int>(history.size()) > (std::max)(1, forget_last_history_))
    history.pop_front();
}

// 刪掉上一筆送出寫進的學習紀錄：整筆一律刪；整句裡的詞只刪送出次數還是 0 的
// （自己單獨選過的詞保留）。結果放在 context 的 forget_last 屬性：
// 「forgotten<Tab>文字」「gone<Tab>文字」（學習紀錄裡已經沒有）「none<Tab>」（沒有可忘掉的）
void ScriptTranslator::ForgetLast(Context* ctx) {
  auto& history = forget_history();
  if (history.empty() || !user_dict_ || user_dict_->readonly()) {
    ctx->set_property("forget_last", "none\t");
    return;
  }
  Remembered item = std::move(history.back());
  history.pop_back();
  FinishSession();  // 送出的交易先寫進去，才不會被之後的寫入蓋回來
  set<string> wholes;
  for (const auto& w : item.written) {
    if (w.whole)
      wholes.insert(w.text);
  }
  int removed = 0;
  set<pair<string, Code>> done;
  for (const auto& w : item.written) {
    if (!done.insert({w.text, w.code}).second)
      continue;
    if (!w.whole && wholes.count(w.text))
      continue;
    DictEntry entry;
    entry.text = w.text;
    entry.code = w.code;
    int commits = 0;
    if (!user_dict_->FetchCommits(entry, &commits))
      continue;
    if (!w.whole && commits > 0)
      continue;
    user_dict_->UpdateEntry(entry, -1);
    ++removed;
  }
  FinishSession();
  LOG(INFO) << "forget_last: '" << item.text << "', " << removed
            << " entries removed.";
  ctx->set_property("forget_last",
                    (removed > 0 ? "forgotten\t" : "gone\t") + item.text);
}

bool ScriptTranslator::HasDigitTonePair(const string& input) const {
  if (!digit_tones_)
    return false;
  for (size_t i = 1; i < input.length(); ++i) {
    if (speller_finals_.find(input[i]) != string::npos &&
        speller_finals_.find(input[i - 1]) != string::npos)
      return true;
  }
  return false;
}

bool ScriptTranslator::EnglishCode(const string& word, Code* code) {
  if (!english_letters_ready_) {
    english_letters_ready_ = true;
    english_letters_.assign(26, -1);
    if (dict_ && dict_->loaded() && dict_->prism()) {
      Prism& prism = *dict_->prism();
      for (int i = 0; i < 26; ++i) {
        int spelling_id = -1;
        if (!prism.GetValue(string(1, 'a' + i), &spelling_id))
          continue;
        for (SpellingAccessor accessor(prism.QuerySpelling(spelling_id));
             !accessor.exhausted(); accessor.Next()) {
          Code one;
          one.push_back(accessor.syllable_id());
          vector<string> syllables;
          if (dict_->Decode(one, &syllables) && syllables.size() == 1 &&
              syllables[0].length() > 1 && syllables[0].back() == '~') {
            english_letters_[i] = accessor.syllable_id();
            break;
          }
        }
      }
    }
  }
  Code result;
  for (char c : word) {
    if (c < 'a' || c > 'z' || english_letters_[c - 'a'] < 0)
      return false;
    result.push_back(english_letters_[c - 'a']);
  }
  *code = std::move(result);
  return true;
}

// 跟整段數字鍵（translator/digit_runs）出得了數字候選的條件相同：中英混輸、判斷表、digit_runs 都要有
size_t ScriptTranslator::HeadPhraseCount() const {
  const string value = engine_->context()->get_property("penglai_head_phrases");
  return value.size() == 1 && value[0] >= '1' && value[0] <= '9'
             ? static_cast<size_t>(value[0] - '0')
             : 0;
}

// 蓬萊（0101）：讀音候選（ScriptSyllabifier::Readings、Navigator::PublishReadings）用的兩個查法
string ScriptTranslator::SyllableText(SyllableId id) {
  vector<string> syllables;
  Code code;
  code.push_back(id);
  if (!dict_ || !dict_->Decode(code, &syllables) || syllables.empty())
    return string();
  return syllables.front();
}

// 這個音節打完整（聲母、韻母、聲調都打）是哪幾個鍵：照 speller/algebra 把音節推一次，取正常拼法
// （不是簡拼、容錯）裡最短的那個。每個音節只算一次
const string& ScriptTranslator::NormalSpelling(SyllableId id) {
  auto found = normal_spellings_.find(id);
  if (found != normal_spellings_.end())
    return found->second;
  string& result = normal_spellings_[id];
  const string syllable = SyllableText(id);
  if (syllable.empty())
    return result;
  if (!speller_projection_) {
    auto projection = New<Projection>();
    Config* config = engine_->schema()->config();
    if (!config || !projection->Load(config->GetList("speller/algebra")))
      return result;
    speller_projection_ = projection;
  }
  Script script;
  script.AddSyllable(syllable);
  speller_projection_->Apply(&script);
  for (const auto& spelling : script) {
    for (const auto& s : spelling.second) {
      if (s.str == syllable && s.properties.type == kNormalSpelling &&
          !s.properties.is_correction &&
          (result.empty() || spelling.first.length() < result.length()))
        result = spelling.first;
    }
  }
  return result;
}

bool ScriptTranslator::DigitLeadReady() const {
  return digit_lead_tones_ && english_lexicon_ && english_judge_ &&
         digit_runs_ && english_max_sentences_ > 0;
}

// 開頭的聲調鍵打不出中文、後面又都是不帶聲調的數字鍵，只給數字（跟 digit_runs 的整段數字同一種候選，
// 選了不寫學習紀錄）。至少兩位，不看 digit_min_length：那是防兩鍵的中文詞（等等、安裝），開頭是聲調鍵就不會是
an<Translation> ScriptTranslator::TranslateDigitLead(const string& input,
                                                     const Segment& segment) {
  auto entry = New<DictEntry>();
  entry->text = input;  // 數字沒有假音節：碼是空的
  entry->weight = -9.0 * std::log(10.0) + english_weight_;
  return New<UniqueTranslation>(
      LiteralPhrase(language(), "digits", segment.start, segment.end, entry));
}

bool ScriptTranslator::RawLead(const string& input) const {
  return !raw_lead_keys_.empty() && !input.empty() &&
         raw_lead_keys_.find(input[0]) != string::npos &&
         (input.length() == 1 ||
          speller_finals_.find(input[1]) == string::npos);
}

// 跟整段數字同一種做法：碼是空的，選了不寫學習紀錄；組字區顯示按鍵原字
an<Translation> ScriptTranslator::TranslateRawLead(const string& input,
                                                   const Segment& segment) {
  auto entry = New<DictEntry>();
  entry->text = input;
  return New<UniqueTranslation>(
      LiteralPhrase(language(), "raw_lead", segment.start, segment.end, entry));
}

}  // namespace rime
