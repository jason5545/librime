//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 蓬萊：script_translator.cc 拆成幾個檔，這裡是它們共用的宣告
//
#ifndef RIME_SCRIPT_TRANSLATOR_INTERNAL_H_
#define RIME_SCRIPT_TRANSLATOR_INTERNAL_H_

#include <fstream>
#include <mutex>
#include <optional>
#include <rime/common.h>
#include <rime/candidate.h>
#include <rime/translation.h>
#include <rime/algo/syllabifier.h>
#include <rime/dict/corrector.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/user_dictionary.h>
#include <rime/gear/english_lexicon.h>
#include <rime/gear/poet.h>
#include <rime/gear/script_translator.h>
#include <rime/gear/translator_commons.h>

namespace rime {

// 蓬萊：打法偵測（translator/typing_style: auto，docs/optimization.md 第 6 項）。所有 session 共用一份（照檔案分開），
// 送出時加計數：最近的音節裡「正常拼法」（打完整、有聲調）幾個、「其他」（只打第一個、完整不帶聲調、聲母＋聲調）幾個。
// 合計超過 kWindow 時兩個一起按比例縮回 kWindow（越早打的佔越少）。合計到 kMinSamples 才判：其他佔 kFullMax 以下
// 是 full，kAbbrevMin 以上是 abbrev，中間維持原本的狀態（遲滯，不會在門檻附近來回跳）。
// 存在使用者資料夾，只有狀態和兩個計數、沒有文字；狀態變了馬上寫，不然每 kSaveEvery 次送出寫一次，最後一個 session 結束時也寫
class TypingStyleTracker {
 public:
  enum State { kUnknown, kFull, kAbbrev };
  static constexpr double kWindow = 200;
  static constexpr double kMinSamples = 50;
  static constexpr double kFullMax = 0.02;
  static constexpr double kAbbrevMin = 0.05;
  static constexpr int kSaveEvery = 16;

  static an<TypingStyleTracker> Get(const path& file) {
    static std::mutex mutex;
    static map<string, weak<TypingStyleTracker>> trackers;
    std::lock_guard<std::mutex> lock(mutex);
    auto& slot = trackers[file.string()];
    if (auto tracker = slot.lock())
      return tracker;
    auto tracker = New<TypingStyleTracker>(file);
    slot = tracker;
    return tracker;
  }

  explicit TypingStyleTracker(const path& file) : file_(file) { Load(); }
  ~TypingStyleTracker() {
    if (unsaved_ > 0)
      Save();
  }

  State state() const { return state_; }
  static const char* Name(State state) {
    return state == kFull ? "full" : state == kAbbrev ? "abbrev" : "unknown";
  }

  void Add(int normal, int other) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (normal + other <= 0)
      return;
    normal_ += normal;
    other_ += other;
    double total = normal_ + other_;
    if (total > kWindow) {
      double k = kWindow / total;
      normal_ *= k;
      other_ *= k;
      total = kWindow;
    }
    State next = state_;
    if (total >= kMinSamples) {
      double ratio = other_ / total;
      if (ratio <= kFullMax)
        next = kFull;
      else if (ratio >= kAbbrevMin)
        next = kAbbrev;
    }
    bool changed = next != state_;
    state_ = next;
    if (changed || ++unsaved_ >= kSaveEvery)
      Save();
  }

 private:
  void Load() {
    std::ifstream in(file_.string());
    string key;
    while (in >> key) {
      if (key == "state") {
        string value;
        in >> value;
        state_ = value == "full" ? kFull : value == "abbrev" ? kAbbrev : kUnknown;
      } else if (key == "toned") {
        in >> normal_;
      } else if (key == "untoned") {
        in >> other_;
      } else {
        string rest;
        std::getline(in, rest);  // 註解
      }
    }
    if (!(normal_ >= 0) || !(other_ >= 0))
      normal_ = other_ = 0;
  }

  void Save() {
    unsaved_ = 0;
    path temp = file_;
    temp += ".new";
    {
      std::ofstream out(temp.string(), std::ios::trunc);
      if (!out)
        return;
      out << "# 蓬萊韻：打法偵測（translator/typing_style）。只有計數、沒有文字；刪掉會從頭數\n"
          << "state " << Name(state_) << "\n"
          << "toned " << normal_ << "\n"
          << "untoned " << other_ << "\n";
      if (!out)
        return;
    }
    std::error_code ec;
    std::filesystem::rename(temp, file_, ec);
    if (ec)
      LOG(WARNING) << "typing_style: can't save " << file_ << ": " << ec.message();
  }

  path file_;
  std::mutex mutex_;
  double normal_ = 0;
  double other_ = 0;
  State state_ = kUnknown;
  int unsaved_ = 0;
};

namespace script_detail {

// 一個詞的碼在音節圖上走的一步：這個音節的邊（起點、終點、邊上的音節和它的屬性）
struct PathEdge {
  size_t start;
  size_t end;
  SyllableId id;
  const EdgeProperties* props;
};

// 字數（UTF-8 的字元數）
inline size_t utf8_length(const string& text) {
  size_t k = 0;
  for (unsigned char c : text)
    k += (c & 0xC0) != 0x80;
  return k;
}

// 定義在 script_syllabifier.cc
bool FindCodePath(const SyllableGraph& graph,
                  const Code& code,
                  UserDictionary* tones,
                  size_t pos,
                  size_t target,
                  vector<PathEdge>* path);

// 定義在 script_sentence.cc
bool same_suffix_graph(const SyllableGraph& a,
                       const SyllableGraph& b,
                       size_t offset);

// 定義在 script_english.cc
an<Phrase> LiteralPhrase(const Language* language,
                         const string& type,
                         size_t start,
                         size_t end,
                         const an<DictEntry>& entry);

}  // namespace script_detail

using script_detail::FindCodePath;
using script_detail::LiteralPhrase;
using script_detail::PathEdge;
using script_detail::same_suffix_graph;
using script_detail::utf8_length;

class ScriptSyllabifier : public PhraseSyllabifier {
 public:
  ScriptSyllabifier(ScriptTranslator* translator,
                    Corrector* corrector,
                    const string& input,
                    size_t start)
      : translator_(translator),
        input_(input),
        start_(start),
        syllabifier_(translator->delimiters(),
                     translator->enable_completion(),
                     translator->strict_spelling()) {
    if (corrector) {
      syllabifier_.EnableCorrection(corrector);
    }
    // 蓬萊：罕用黏合音節照打法決定要不要改成簡拼類型（打法 full 時不改）
    syllabifier_.SetGlueSpellings(translator->glue_spellings());
  }

  Spans Syllabify(const Phrase* phrase) override;
  Spans SyllabifyRange(size_t from, size_t to) override;
  string Readings(const Phrase& first, const string& context_input) override;
  // 蓬萊：打法偵測。這個候選每個音節在音節圖上的邊：正常拼法（打完整、有聲調；罕用黏合音節改成簡拼類型的
  // 也算，照那段按鍵查 prism）加到 normal，其他（只打第一個、完整不帶聲調、聲母＋聲調）加到 other；英文字母的假音節不算
  void CountSpellingTypes(const Phrase& phrase, int* normal, int* other) const;
  size_t BuildSyllableGraph(Prism& prism);
  void ApplyReadingLocks();
  string GetPreeditString(const Phrase& cand) const;
  string GetOriginalSpelling(const Phrase& cand) const;
  bool IsCorrection(const Code& code, size_t code_length) const;
  // 蓬萊：這條路有沒有用到按鍵模型的建議邊（SyllableGraph::weak），從 start 到 end
  bool UsesWeak(const Code& code, size_t start, size_t end,
                bool untoned_only = false) const;

  const SyllableGraph& syllable_graph() const { return syllable_graph_; }
  // 這個碼在音節圖上從 from 走到 to（相對這段輸入的位置）每個音節走的邊；走不到回傳 false
  bool FindPath(const Code& code,
                size_t from,
                size_t to,
                vector<PathEdge>* path) const {
    return FindCodePath(syllable_graph_, code,
                        translator_ ? translator_->user_dict() : nullptr, from,
                        to, path);
  }
  // 蓬萊：建過幾次圖（ScriptTranslation::MainRow 的備忘照它判斷音節圖換過沒有）
  size_t build_count() const { return build_count_; }

 protected:
  ScriptTranslator* translator_;
  string input_;
  size_t start_;
  Syllabifier syllabifier_;
  SyllableGraph syllable_graph_;
  size_t build_count_ = 0;
};

// 蓬萊：SentenceCache 每個起點查到的詞（WordGraph 的一列）和查詢讀過的最遠位置（水位）
struct SentenceCacheRow {
  an<map<int, DictEntryList>> entries;
  size_t watermark = 0;
};

class ScriptTranslation : public Translation {
 public:
  ScriptTranslation(ScriptTranslator* translator,
                    Corrector* corrector,
                    Poet* poet,
                    const string& input,
                    size_t start,
                    size_t end_of_input,
                    int max_sentences,
                    double sentence_cutoff_threshold)
      : translator_(translator),
        poet_(poet),
        input_(input),
        start_(start),
        end_of_input_(end_of_input),
        syllabifier_(
            New<ScriptSyllabifier>(translator, corrector, input, start)),
        corrector_(corrector),
        max_sentences_(max_sentences),
        sentence_cutoff_threshold_(sentence_cutoff_threshold) {
    set_exhausted(true);
    max_corrections_ = static_cast<size_t>(translator->max_corrections());
    scored_correction_ = corrector && corrector->Scored();
  }
  bool Evaluate(Dictionary* dict, UserDictionary* user_dict);
  virtual bool Next();
  virtual an<Candidate> Peek();
  // 蓬萊：按鍵層語言辨識的候選、排在後面的字母串和數字（ScriptTranslator::Query 排位置用，Evaluate 之後才有）
  const vector<an<Phrase>>& keylid_candidates() const { return keylid_; }
  set<const Candidate*> late_candidates() const {
    set<const Candidate*> late;
    for (const auto& c : english_late_)
      late.insert(c.get());
    return late;
  }
  // 蓬萊：拆法比較（同一段輸入的兩種切法比整句分數）。選字時吃幾個鍵用；之後別的切法比較也接這三個
  // 每個起點查詞典、學習紀錄成 WordGraph（音節圖要先建好）。SentenceCache 快照查過、水位沒碰到不同處的列直接沿用
  // （只讀快照）；rows 不是空的時記下每一列
  WordGraph LookupWordGraph(Dictionary* dict,
                            UserDictionary* user_dict,
                            map<int, SentenceCacheRow>* rows);
  // 蓬萊：主音節圖從 start_pos 查到的一列（學習紀錄、詞典，跟 LookupWordGraph 同一套查法和參數）。這次的圖查過
  // （或 LookupWordGraph 從快照沿用過）的記在 row_memo_，英文段的最後一段跟主路徑共用；圖重建了就清掉
  const SentenceCacheRow& MainRow(Dictionary* dict,
                                  UserDictionary* user_dict,
                                  size_t start_pos);
  map<size_t, SentenceCacheRow> row_memo_;
  size_t row_memo_build_ = 0;
  void SyncRowMemo() {
    if (row_memo_build_ != syllabifier_->build_count()) {
      row_memo_.clear();
      row_memo_build_ = syllabifier_->build_count();
    }
  }
  // 這份翻譯的整句：位置換成整段輸入的、切點照這份音節圖
  const an<Sentence>& Adopt(const an<Sentence>& sentence) {
    sentence->Offset(start_);
    sentence->set_syllabifier(syllabifier_);
    return sentence;
  }
  // 從音節圖的 from 起跑 Poet 到結尾，第一個詞固定成 first（終點 first_end），回傳整句分數；到不了結尾時沒有值。
  // Poet 的 beam 狀態不能沿用快照：固定第一個詞之後，每個位置的狀態都跟沒固定時不同
  std::optional<double> ScoreSplit(const WordGraph& graph,
                                   size_t from,
                                   const an<DictEntry>& first,
                                   size_t first_end,
                                   const string& preceding_text);
  // 這張詞圖最通順的一句：跟這段輸入出整句時同一個做法（整句候選數一樣，beam 寬度才一樣）；組不出來是空的
  an<Sentence> BestSentence(const WordGraph& graph,
                            size_t total_length,
                            const string& preceding_text);
  // 換成 alternative 的條件：有分數，而且比 base 多贏 penalty 以上（base 到不了結尾時有分數就換）
  static bool PreferSplit(std::optional<double> base,
                          std::optional<double> alternative,
                          double penalty) {
    return alternative && (!base || *alternative > *base + penalty);
  }
  // 選字時決定 selected 吃幾個鍵（這份翻譯的輸入從 selected 的起點到整段輸入的結尾）：selected 最後一個詞
  // 在同一個起點有同樣文字、吃更多鍵的詞條時，兩種吃法各算 ScoreSplit，多吃的贏了就回傳換過的候選。
  // evaluated：有沒有走到比較
  an<Phrase> ExtendSelected(Dictionary* dict,
                            UserDictionary* user_dict,
                            const an<Phrase>& selected,
                            const string& preceding_text,
                            bool* evaluated);
  // 蓬萊：整句第一個詞那一段（這份翻譯的起點到第一個詞的結尾）的詞，最多 count 個：整句自己的第一個詞排最前，
  // 接著照平常的順序（學習紀錄、詞典）；容錯來的、聯想補完的不算。第一個詞超過四個音節（學過的長句整段是
  // 一個詞條）時，改取整句開頭最長、四個音節以內的詞那一段。只讀，不移動出候選的位置
  // （HeadTranslation 把它們排在整句後面）
  vector<an<Phrase>> HeadPhrases(const Sentence& sentence, size_t count);

 protected:
  // 候選的組字區文字、註解（修成的讀音、原本的拼法）；chinese：照音節切（英文候選不用）
  void Decorate(const an<Phrase>& candidate, bool chinese);
  bool CheckEmpty();
  bool PrepareCandidate();
  template <class QueryResult>
  void EnrollEntries(map<int, DictEntryList>& entries_by_end_pos,
                     const an<QueryResult>& query_result,
                     size_t start_pos = 0,
                     bool skip_weak = false);
  WordGraph PrepareForMakingSentence(Dictionary* dict,
                                     UserDictionary* user_dict);
  an<Sentence> MakeSentence(Dictionary* dict, UserDictionary* user_dict);
  deque<an<Sentence>> MakeSentences(Dictionary* dict,
                                    UserDictionary* user_dict);
  // 蓬萊：英文單字進整句
  void MakeEnglishCandidates(Dictionary* dict, UserDictionary* user_dict);
  bool EnrollSegment(Dictionary* dict,
                     UserDictionary* user_dict,
                     size_t seg_start,
                     size_t seg_end,
                     map<pair<size_t, size_t>, an<WordGraph>>* cache,
                     WordGraph* graph);
  bool PhrasesExhausted() const;
  // 還沒放英文候選時的第一候選（判斷用；不改變之後出候選的順序）
  an<Phrase> PeekFirstCandidate();
  // 蓬萊：候選排序（translator/long_phrase_quota、recent_phrase_max，docs/optimization.md 第 4 項第 1 條）。
  // 整句、整段剛好的詞照原本的順序先出（第一個候選一定不動）；接著是學習紀錄裡最近打過的詞（recent_）；
  // 再來照原本的順序，只是蓋不住整段、三個音節以上的詞每種長度出到名額就先收著（deferred_），其他都出完才出
  void PickRecentPhrases(UserDictionary* user_dict);
  // 蓬萊 4D：整段剛好有詞、本來不組整句的短輸入照樣組，決定那一句排第幾（sentence_from_）
  bool WantShortSentence() const;
  void PlaceShortSentence(bool has_user_head);
  // 蓬萊：按鍵模型。整段剛好的詞是容錯來的（不算可靠，所以組了整句）：它的分數贏過最好的整句就排第一
  void PlaceCorrectionHead(size_t consumed);
  bool LearnedSuggestion(const DictEntry& entry) const;
  size_t sentence_from_ = 0;  // 整句從第幾個候選起出（4D 沒贏時不是 0）
  bool HeadDone() const;
  an<Phrase> MakePhrase(const an<DictEntry>& entry,
                        size_t code_length,
                        bool user) const;
  struct Deferred {
    an<DictEntry> entry;
    size_t code_length;
    bool user;
  };
  an<Phrase> MakePhrase(const Deferred& d) const {
    return MakePhrase(d.entry, d.code_length, d.user);
  }
  // 學習紀錄、詞典的詞還有沒有沒出完的長度
  bool UserLeft() const {
    return user_phrase_ && user_phrase_iter_ != user_phrase_->rend();
  }
  bool SysLeft() const { return phrase_ && phrase_iter_ != phrase_->rend(); }
  // 這個長度的下一個詞條，這個長度出完了就換下一個長度
  void NextUser() {
    if (!user_phrase_iter_->second.Next())
      ++user_phrase_iter_;
  }
  void NextSys() {
    if (!phrase_iter_->second.Next())
      ++phrase_iter_;
  }
  vector<pair<an<DictEntry>, size_t>> recent_;  // 新到舊；（詞條, 蓋住幾個鍵）
  set<const DictEntry*> recent_set_;            // 原本的位置輪到時跳過
  size_t recent_index_ = 0;
  deque<Deferred> deferred_;
  // 蓬萊：按鍵模型。整段照打就有詞典詞時，第一個候選要是照打的；排在它前面的容錯詞先收著，第一個候選之後出
  bool hold_corrections_ = false;
  deque<Deferred> held_;
  size_t held_at_ = 1;  // 收著的容錯詞從第幾個候選起出
  map<size_t, int> quota_used_;  // 音節數 → 蓋不住整段的詞出了幾個
  set<string> quota_texts_;      // 算過名額的詞

  ScriptTranslator* translator_;
  Poet* poet_;
  string input_;
  size_t start_;
  size_t end_of_input_;
  an<ScriptSyllabifier> syllabifier_;

  an<DictEntryCollector> phrase_;
  an<UserDictEntryCollector> user_phrase_;
  deque<an<Sentence>> sentences_;
  deque<an<Phrase>> english_;
  // 含單字表外字母串的英文句、數字（沒排第一的）：排在第 english_letter_position 個
  deque<an<Phrase>> english_late_;
  // 判斷說英文句比原本的第一候選通順：english_ 的第一句排第一
  bool english_first_ = false;
  // 按鍵層語言辨識（translator/english_keylid）的候選：不從這裡出，ScriptTranslator::Query 另外排
  vector<an<Phrase>> keylid_;

  an<Phrase> candidate_ = nullptr;
  size_t candidate_index_ = 0;
  size_t chinese_index_ = 0;  // 出過幾個英文以外的候選
  enum CandidateSource {
    kUninitialized,
    kUserPhrase,
    kSysPhrase,
    kSentence,
    kEnglish,
    kEnglishLate,
    kRecent,
    kDeferred,
    kHeld,
  };
  CandidateSource candidate_source_ = kUninitialized;
  // 下一個候選從哪裡來、是哪一個（PrepareCandidate 用；沒有候選時是 kUninitialized、nullptr）
  bool Take(CandidateSource source, an<Phrase> candidate) {
    candidate_source_ = source;
    candidate_ = std::move(candidate);
    return source != kUninitialized;
  }

  DictEntryCollector::reverse_iterator phrase_iter_;
  UserDictEntryCollector::reverse_iterator user_phrase_iter_;

  size_t max_corrections_ = 4;
  size_t correction_count_ = 0;
  int max_sentences_ = 1;
  double sentence_cutoff_threshold_ = 0.1;

  Corrector* corrector_;
  bool scored_correction_ = false;  // 蓬萊：按鍵模型
};

// 蓬萊：按鍵層語言辨識的候選（translator/english_keylid）排在第 position 個起、到那一頁結束：前面 position − 1 個
// 照原本的順序；原本在這一頁剩下位置的字母串、數字（english_late_）先往前挪（不被擠到下一頁），接著按鍵層的候選
// （最多 max 個），這一頁其他原本的候選和後面的照原本的順序往後。包在前文重排（ContextualTranslation）外面：
// 重排會把同一段的詞一起按前文排序，插在裡面會把一段切成兩段，前面的順序就變了。
// 數位置時照臺灣字形去重：後面的 simplifier@zh_hant_tw 會把「纔會」換成「才會」，uniquifier 再拿掉重複的，
// 照原本的字數的話，按鍵層的候選會往前補到第 position − 1 個（10/30 tests-i2 有 4 題）
class KeylidTranslation : public Translation {
 public:
  KeylidTranslation(an<Translation> inner,
                    vector<an<Phrase>> keylid,
                    set<const Candidate*> late,
                    an<EnglishJudge> judge,
                    size_t position,
                    size_t page_size,
                    size_t max)
      : inner_(std::move(inner)),
        keylid_(std::move(keylid)),
        late_(std::move(late)),
        judge_(std::move(judge)),
        before_(position > 0 ? position - 1 : 0),
        page_size_((std::max)(static_cast<size_t>(1), page_size)),
        max_(max) {
    set_exhausted(keylid_.empty() && inner_->exhausted());
  }
  bool Next() override {
    if (exhausted())
      return false;
    Fill();
    if (!queue_.empty())
      queue_.pop_front();
    else
      inner_->Next();
    set_exhausted(queue_.empty() && inner_->exhausted());
    return !exhausted();
  }
  an<Candidate> Peek() override {
    if (exhausted())
      return nullptr;
    Fill();
    if (!queue_.empty())
      return queue_.front();
    return inner_->Peek();
  }

 private:
  void Fill() {
    if (filled_)
      return;
    filled_ = true;
    set<string> texts;  // 臺灣字形，數過的
    auto take = [&](size_t* count) {
      auto c = inner_->Peek();
      inner_->Next();
      if (c && texts.insert(judge_ ? judge_->TaiwanVariants(c->text())
                                   : c->text())
                   .second)
        ++*count;
      return c;
    };
    size_t count = 0;
    while (count < before_ && !inner_->exhausted()) {
      if (auto c = take(&count))
        queue_.push_back(c);
    }
    const size_t page_end =
        (before_ / page_size_ + 1) * page_size_;  // 第 position 個那一頁的結尾
    const size_t room = page_end - before_;
    vector<an<Candidate>> late, rest;
    size_t here = 0;
    while (here < room && !inner_->exhausted()) {
      if (auto c = take(&here))
        (late_.count(c.get()) ? late : rest).push_back(c);
    }
    queue_.insert(queue_.end(), late.begin(), late.end());
    const size_t k = (std::min)(
        {keylid_.size(), max_, room > late.size() ? room - late.size() : 0});
    queue_.insert(queue_.end(), keylid_.begin(), keylid_.begin() + k);
    queue_.insert(queue_.end(), rest.begin(), rest.end());
    set_exhausted(queue_.empty() && inner_->exhausted());
  }

  an<Translation> inner_;
  vector<an<Phrase>> keylid_;
  set<const Candidate*> late_;
  an<EnglishJudge> judge_;
  size_t before_;
  size_t page_size_;
  size_t max_;
  bool filled_ = false;
  deque<an<Candidate>> queue_;
};

// 蓬萊：整句後面排前段的詞（手機的候選列照 Gboard：整句｜前段的詞｜前段的詞）。前端設了 property
// penglai_head_phrases（個數）才包這一層，沒設時整條路都不走。第一個候選是兩個詞以上的整句時，接著出
// 整句第一個詞那一段的詞（ScriptTranslation::HeadPhrases），然後才是原本的第二個候選；後面輪到一樣的字時跳過
// （裡面的 DistinctTranslation 本來就不出重複的字）。包在前文重排外面：裡面的順序不變
class HeadTranslation : public Translation {
 public:
  HeadTranslation(an<Translation> inner,
                  an<ScriptTranslation> source,
                  size_t count)
      : inner_(std::move(inner)), source_(std::move(source)), count_(count) {
    set_exhausted(inner_->exhausted());
  }
  bool Next() override {
    if (exhausted())
      return false;
    if (!head_.empty()) {
      head_.pop_front();
    } else {
      auto current = inner_->Peek();
      inner_->Next();
      if (first_) {
        first_ = false;
        if (auto sentence = As<Sentence>(current)) {
          for (const auto& phrase : source_->HeadPhrases(*sentence, count_)) {
            head_.push_back(phrase);
            texts_.insert(phrase->text());
          }
        }
      }
    }
    if (head_.empty()) {
      while (!texts_.empty() && !inner_->exhausted() &&
             texts_.count(inner_->Peek()->text()))
        inner_->Next();
    }
    set_exhausted(head_.empty() && inner_->exhausted());
    return !exhausted();
  }
  an<Candidate> Peek() override {
    if (exhausted())
      return nullptr;
    return head_.empty() ? inner_->Peek() : head_.front();
  }

 private:
  an<Translation> inner_;
  an<ScriptTranslation> source_;
  size_t count_;
  bool first_ = true;
  deque<an<Candidate>> head_;
  set<string> texts_;
};

// 蓬萊：跨按鍵沿用的整句材料。
// 每個鍵 ScriptTranslation 都從頭切音節、對音節圖的每個起點查一次學習紀錄和詞典、Poet 從頭造句，
// 延遲跟已經打的鍵數成正比（10/30 量：第 1 鍵 0.07 ms，第 21–30 鍵 1.3 ms）。這裡留著上一次的音節圖、
// 每個起點查到的詞（WordGraph 的一列）和查詢讀過的最遠位置（水位）、Poet 每個位置的 beam 狀態、
// 英文段自己切音節查到的詞。新的一鍵先找出新舊音節圖第一個不同的位置 D（從那個位置出去的邊不同，
// 或到了任一邊的結尾）：水位 < D 的起點，查詢讀過的邊和結尾的比較都沒變，結果一定相同，直接沿用；
// 其他重查。Poet 沿用第一個重查的起點以前的狀態（Poet::MakeSentences 的 reuse_upto）。
// 詞典、讀音變體、隱藏詞清單、學習紀錄（任何寫入、交易）變了就整個清掉。沿用的詞條是同一批物件：
// WordGraph 的詞條只有 Poet 讀，整句是複製詞條內容，不會改到它們
struct SentenceCache {
  struct Key {
    const Dictionary* dict = nullptr;
    const UserDictionary* user_dict = nullptr;
    string variant;
    int blacklist_version = 0;
    size_t user_version = 0;
    bool glue = false;  // 罕用黏合音節有沒有改成簡拼類型（打法模型）：音節圖不同
    bool operator==(const Key& o) const {
      return dict == o.dict && user_dict == o.user_dict &&
             variant == o.variant && blacklist_version == o.blacklist_version &&
             user_version == o.user_version && glue == o.glue;
    }
  };
  using Row = SentenceCacheRow;
  // 英文段：起點、終點、那段輸入、是不是最後一段（EnrollSegment）
  using SegmentKey = std::tuple<size_t, size_t, string, bool>;

  // 一次 PrepareForMakingSentence 的結果。全碼打字時，每按一個聲調鍵整段都是正常拼法，Syllabifier
  // 會把整張圖的簡拼刪掉，下一鍵又回來：相鄰兩鍵的圖從頭就不同，所以留最近幾次的，各自比
  struct Snapshot {
    an<ScriptSyllabifier> syllabifier;  // rows 用的音節圖
    map<int, Row> rows;
    an<PoetStates> poet;  // 用這份 rows 算的 beam 狀態（被後來的拿走、或沒算時是空的）
    string poet_context;
    int poet_count = 0;
    size_t poet_total = 0;
  };
  static constexpr size_t kMaxSnapshots = 4;

  Key key;
  deque<Snapshot> snapshots;  // 最近的在前面
  // 這次 PrepareForMakingSentence 算給 MakeSentences 的：拿來接著算的 beam 狀態和能沿用到哪
  an<PoetStates> poet_source;
  int poet_reuse = -1;
  string poet_context;
  int poet_count = 0;
  size_t poet_total = 0;
  map<SegmentKey, an<WordGraph>> segments, last_segments;

  void Reset(const Key& k) {
    key = k;
    snapshots.clear();
    poet_source.reset();
    poet_reuse = -1;
    segments.clear();
    last_segments.clear();
  }

  bool FindSegment(const SegmentKey& k, an<WordGraph>* part) {
    auto found = segments.find(k);
    if (found == segments.end()) {
      found = last_segments.find(k);
      if (found == last_segments.end())
        return false;
      segments[k] = found->second;
    }
    *part = found->second;
    return true;
  }
};

template <class QueryResult>
void ScriptTranslation::EnrollEntries(
    map<int, DictEntryList>& entries_by_end_pos,
    const an<QueryResult>& query_result,
    size_t start_pos,
    bool skip_weak) {
  if (query_result) {
    for (auto& y : *query_result) {
      DictEntryList& homophones = entries_by_end_pos[y.first];
      while (homophones.size() < translator_->max_homophones() &&
             !y.second.exhausted()) {
        auto e = y.second.Peek();
        // 蓬萊：按鍵模型的建議邊不進整句，也不佔名額
        if (!skip_weak || !syllabifier_->UsesWeak(e->code, start_pos, y.first))
          homophones.push_back(e);
        if (!y.second.Next())
          break;
      }
    }
  }
}

}  // namespace rime

#endif  // RIME_SCRIPT_TRANSLATOR_INTERNAL_H_
