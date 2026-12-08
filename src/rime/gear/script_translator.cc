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
#include <rime/gear/translator_commons.h>

// static const char* quote_left = "\xef\xbc\x88";
// static const char* quote_right = "\xef\xbc\x89";

namespace rime {

// 蓬萊（speller/digit_lead_tones）：跟 abc_segmentor 同一個標籤
static const char kDigitLeadTag[] = "digit_lead";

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

namespace {

// 一個詞的碼在音節圖上走的一步：這個音節的邊（起點、終點、邊上的音節和它的屬性）
struct PathEdge {
  size_t start;
  size_t end;
  SyllableId id;
  const EdgeProperties* props;
};

// 照 code 從 pos 走到 target，同一個起點先試長的拼法（favor longer spellings）；走得到時 path 是每個音節走的邊。
// 蓬萊 0082：學習紀錄靠同音節的輕聲／其他聲調查到的詞（UserDictionary::ToneSiblings），碼裡的音節不在邊上，
// 對不上時改找同一組的音節，path 記的是邊上實際的那個音節
bool FindCodePath(const SyllableGraph& graph,
                  const Code& code,
                  UserDictionary* tones,
                  size_t pos,
                  size_t target,
                  vector<PathEdge>* path) {
  if (path->size() == code.size())
    return pos == target;
  auto z = graph.edges.find(pos);
  if (z == graph.edges.end())
    return false;
  SyllableId syllable_id = code.at(path->size());
  for (const auto& y : boost::adaptors::reverse(z->second)) {
    if (y.first > target)
      continue;
    auto x = y.second.find(syllable_id);
    if (x == y.second.end() && tones) {
      for (SyllableId sibling : tones->ToneSiblings(syllable_id)) {
        x = y.second.find(sibling);
        if (x != y.second.end())
          break;
      }
    }
    if (x != y.second.end()) {
      path->push_back({pos, y.first, x->first, &x->second});
      if (FindCodePath(graph, code, tones, y.first, target, path))
        return true;
      path->pop_back();
    }
  }
  return false;
}

}  // anonymous namespace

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
        enable_correction_(corrector),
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
  bool IsNormalSpelling() const;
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

  DictEntryCollector::reverse_iterator phrase_iter_;
  UserDictEntryCollector::reverse_iterator user_phrase_iter_;

  size_t max_corrections_ = 4;
  size_t correction_count_ = 0;
  int max_sentences_ = 1;
  double sentence_cutoff_threshold_ = 0.1;

  Corrector* corrector_;
  bool enable_correction_;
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

namespace {

// 兩條邊相同：b 的位置都平移 offset 之後跟 a 逐欄位相同
bool same_edge(const EdgeProperties& a,
               const EdgeProperties& b,
               size_t offset) {
  const auto& p = a.ambiguous_source_positions;
  const auto& q = b.ambiguous_source_positions;
  return a.type == b.type && a.end_pos == b.end_pos + offset &&
         a.credibility == b.credibility && a.tips == b.tips &&
         a.is_correction == b.is_correction &&
         std::equal(p.begin(), p.end(), q.begin(), q.end(),
                    [offset](size_t u, size_t v) { return u == v + offset; });
}

// 同一個起點出去的邊（終點、音節、每個欄位）相同，b 的位置都平移 offset
bool same_edges(const EndVertexMap& a,
                const EndVertexMap& b,
                size_t offset = 0) {
  return std::equal(
      a.begin(), a.end(), b.begin(), b.end(),
      [offset](const auto& i, const auto& j) {
        return i.first == j.first + offset &&
               std::equal(i.second.begin(), i.second.end(), j.second.begin(),
                          j.second.end(),
                          [offset](const auto& k, const auto& l) {
                            return k.first == l.first &&
                                   same_edge(k.second, l.second, offset);
                          });
      });
}

// 新舊音節圖第一個不同的位置：從那個位置出去的邊不同，或到了任一邊的結尾（interpreted_length）。
// 查詞只讀 indices（edges 轉置來的）和 interpreted_length，位置都 < D 時兩邊讀到的一樣
size_t first_difference(const SyllableGraph& a, const SyllableGraph& b) {
  size_t limit = (std::min)(a.interpreted_length, b.interpreted_length);
  // 鎖住讀音的位置不同（0101）：邊一樣，學習紀錄查到的也可能不同，從最前面不同的那個位置起算不同
  if (a.locked != b.locked) {
    for (size_t pos : a.locked)
      if (!b.locked.count(pos))
        limit = (std::min)(limit, pos);
    for (size_t pos : b.locked)
      if (!a.locked.count(pos))
        limit = (std::min)(limit, pos);
  }
  auto i = a.edges.begin();
  auto j = b.edges.begin();
  for (; i != a.edges.end() && j != b.edges.end(); ++i, ++j) {
    if (i->first != j->first)
      return (std::min)({limit, i->first, j->first});
    if (i->first >= limit)
      return limit;
    if (!same_edges(i->second, j->second))
      return i->first;
  }
  if (i != a.edges.end())
    return (std::min)(limit, i->first);
  if (j != b.edges.end())
    return (std::min)(limit, j->first);
  return limit;
}

// 蓬萊：b 是從 offset 起到輸入結尾那段自己切的音節圖，a 是整段的。a 在 offset 以後的邊（起點、終點、音節、
// 每個欄位，位置都平移 offset）跟 b 逐條相同、interpreted_length 也對得上時，從 b 的每個頂點查詞跟從 a 的
// 對應頂點查詞讀到的一樣（查詞只讀起點以後的 indices，indices 是 edges 轉置來的，和 interpreted_length）
bool same_suffix_graph(const SyllableGraph& a,
                       const SyllableGraph& b,
                       size_t offset) {
  if (a.interpreted_length != b.interpreted_length + offset ||
      a.input_length != b.input_length + offset)
    return false;
  // 鎖住讀音的位置（0101）也要對得上
  for (size_t pos : b.locked)
    if (!a.locked.count(pos + offset))
      return false;
  for (size_t pos : a.locked)
    if (pos >= offset && !b.locked.count(pos - offset))
      return false;
  auto i = a.edges.lower_bound(offset);
  auto j = b.edges.begin();
  for (; i != a.edges.end() && j != b.edges.end(); ++i, ++j) {
    if (i->first != j->first + offset ||
        !same_edges(i->second, j->second, offset))
      return false;
  }
  return i == a.edges.end() && j == b.edges.end();
}

bool same_entry(const DictEntry& a, const DictEntry& b) {
  return a.text == b.text && a.comment == b.comment && a.preedit == b.preedit &&
         a.code == b.code && a.custom_code == b.custom_code &&
         a.weight == b.weight && a.quality_len == b.quality_len &&
         a.commit_count == b.commit_count &&
         a.remaining_code_length == b.remaining_code_length &&
         a.matching_code_size == b.matching_code_size;
}

bool same_entries(const DictEntryList& a, const DictEntryList& b) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                    [](const an<DictEntry>& x, const an<DictEntry>& y) {
                      return x == y || same_entry(*x, *y);
                    });
}

// 兩份 rows（起點 → 終點 → 詞條）裡，終點 ≤ R 的每一格（有沒有這一格、詞條逐欄位）都相同的最大 R
int same_entries_upto(const map<int, SentenceCache::Row>& a,
                      const map<int, SentenceCache::Row>& b) {
  int first_diff = (std::numeric_limits<int>::max)();
  auto diff_at = [&](int end_pos) {
    if (end_pos < first_diff)
      first_diff = end_pos;
  };
  auto i = a.begin();
  auto j = b.begin();
  while (i != a.end() || j != b.end()) {
    if (j == b.end() || (i != a.end() && i->first < j->first)) {
      if (i->first >= first_diff)
        break;
      if (!i->second.entries->empty())
        diff_at(i->second.entries->begin()->first);
      ++i;
    } else if (i == a.end() || j->first < i->first) {
      if (j->first >= first_diff)
        break;
      if (!j->second.entries->empty())
        diff_at(j->second.entries->begin()->first);
      ++j;
    } else {
      if (i->first >= first_diff)
        break;
      if (i->second.entries != j->second.entries) {
        const auto& x = *i->second.entries;
        const auto& y = *j->second.entries;
        auto k = x.begin();
        auto l = y.begin();
        while ((k != x.end() || l != y.end())) {
          if (l == y.end() || (k != x.end() && k->first < l->first)) {
            diff_at(k->first);
            break;
          }
          if (k == x.end() || l->first < k->first) {
            diff_at(l->first);
            break;
          }
          if (k->first >= first_diff)
            break;
          if (!same_entries(k->second, l->second)) {
            diff_at(k->first);
            break;
          }
          ++k;
          ++l;
        }
      }
      ++i;
      ++j;
    }
  }
  return first_diff == (std::numeric_limits<int>::max)() ? first_diff
                                                         : first_diff - 1;
}

}  // namespace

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

// ScriptSyllabifier implementation

// 蓬萊（0072）：修正邊（按鍵模型、容錯）可能一次蓋住好幾個照打的音節（m/n␣ 刪掉 n 修成 ㄩㄥˉ），
// 切點只放邊的兩端的話，← 會跳過中間照打的音節（6 → 4 → 0）。從 from 到 to 只走不是修正的邊，
// 找音節最少的一條，中間的切點只留像是照打的音節邊界的：前一段以聲調鍵結尾（ㄕˋ|ㄨˋ），或前一段不是
// 單獨一個聲母、下一段從聲母開始（ㄩㄥ|ㄙˉ）。打錯的只是一個音節時（ㄒㄧㄝ˙ 打成 ㄒㄧㄡ˙、ㄒㄒㄧㄝˋ 連按兩下）
// 照打雖然也切得成 ㄒ|ㄧㄡ˙、ㄒ|ㄒㄧㄝˋ，前一段是單獨的聲母或下一段不從聲母開始，不補
//
// 0077：打法是 abbrev（常常只打第一個注音）時，單獨一個聲母本來就是一個照打的音節，前一段是單獨的聲母、
// 下一段從聲母開始也補（be e.␣ 是 ㄖ ㄍ ㄍㄡˉ，按鍵模型把連按兩下的 ㄍ 刪掉修成「乳溝」，← 從 5 直接跳到 1、
// ㄍ|ㄍㄡˉ 那個切點不見）。只打完整注音、還不知道打法的人照舊不補
// 從 from 只走不是修正的邊、音節最少的一條到 to（經過的切點，含兩端）。to 到不了時：
// to_reachable 是 false 就回空的；是 true 就改走到 to 之前走得到的最遠那一點（0081）
static vector<size_t> TypedPath(const SyllableGraph& graph,
                                size_t from,
                                size_t to,
                                bool to_reachable = false) {
  map<size_t, size_t> prev;  // 終點 → 前一個切點
  vector<size_t> frontier{from};
  while (!frontier.empty() && !prev.count(to)) {
    vector<size_t> next_frontier;
    for (size_t pos : frontier) {
      auto start_iter = graph.edges.find(pos);
      if (start_iter == graph.edges.end())
        continue;
      for (const auto& end_entry : start_iter->second) {
        size_t end = end_entry.first;
        if (end <= pos || end > to || end == from || prev.count(end))
          continue;
        bool normal = false;
        for (const auto& spelling : end_entry.second) {
          if (!spelling.second.is_correction) {
            normal = true;
            break;
          }
        }
        if (!normal)
          continue;
        prev[end] = pos;
        next_frontier.push_back(end);
      }
    }
    frontier = std::move(next_frontier);
  }
  vector<size_t> path;
  if (!prev.count(to)) {
    if (!to_reachable || prev.empty())
      return path;
    to = prev.rbegin()->first;
  }
  for (size_t pos = to; pos != from; pos = prev[pos])
    path.push_back(pos);
  path.push_back(from);
  std::reverse(path.begin(), path.end());
  return path;
}

static vector<size_t> TypedStops(const SyllableGraph& graph,
                                 const string& input,
                                 size_t from,
                                 size_t to,
                                 bool lone_initials) {
  vector<size_t> path = TypedPath(graph, from, to);
  vector<size_t> stops;
  for (size_t i = 1; i + 1 < path.size(); ++i) {
    size_t a = path[i - 1], p = path[i];
    if (p == 0 || p >= input.length())
      continue;
    bool toned = PenglaiKeyCorrector::IsToneKey(input[p - 1]);
    bool lone_initial =
        p - a == 1 && PenglaiKeyCorrector::IsInitialKey(input[a]);
    if (toned || ((lone_initials || !lone_initial) &&
                  PenglaiKeyCorrector::IsInitialKey(input[p])))
      stops.push_back(p);
  }
  return stops;
}

Spans ScriptSyllabifier::Syllabify(const Phrase* phrase) {
  Spans result;
  vector<PathEdge> path;
  if (!FindPath(phrase->code(), phrase->start() - start_,
                phrase->end() - start_, &path))
    return result;
  const bool abbrev_style = translator_->typing_style() == "abbrev";
  vector<size_t> vertices{start_};
  for (const auto& e : path) {
    // 修正邊多放中間照打的切點
    if (e.props->is_correction) {
      for (size_t stop : TypedStops(syllable_graph_, input_, e.start, e.end,
                                    abbrev_style))
        vertices.push_back(start_ + stop);
    }
    vertices.push_back(start_ + e.end);
  }
  result.set_vertices(std::move(vertices));
  return result;
}

// 蓬萊（0081）：反白的候選只蓋住前段，前面的候選又沒有一個在反白結尾有切點時（Jason 11/25：
// 2joji3ap7u.ctj42c 第一個是「的為我們有好處的話」ㄉ|ㄨㄟ，↓ 到「等我」ㄉ ㄨ，後段從 ㄟ 開始，
// 沒有候選切在那裡），0070 照上游後段不加切點，← 從 17 一下跳到 2。改成照音節圖從反白結尾
// 只走不是修正的邊、音節最少的一條，每個音節停一次；走不到結尾就停在走得到的最遠那一點
Spans ScriptSyllabifier::SyllabifyRange(size_t from, size_t to) {
  Spans result;
  if (from < start_ || to <= from)
    return result;
  vector<size_t> path =
      TypedPath(syllable_graph_, from - start_, to - start_, true);
  if (path.size() < 2)
    return result;
  vector<size_t> vertices;
  for (size_t p : path)
    vertices.push_back(start_ + p);
  result.set_vertices(std::move(vertices));
  return result;
}

// 蓬萊（0101）：讀音候選。沿著候選 first 的音節一個一個看，第一個「這段按鍵還有不只一種讀法」的音節
// （只打第一個注音、沒打聲調）就是對象；列出它的讀法：這個候選用的那個排最前，其他照這個位置起頭的詞
// （學習紀錄、詞典）裡那個讀法最好的比重排。回傳要寫進 property penglai_readings 的字串：
// 第一行「起點\t終點\t整段輸入」（輸入的位置），之後每行「讀音\t完整拼法（按鍵）」；沒有對象是空字串。只讀
string ScriptSyllabifier::Readings(const Phrase& first,
                                   const string& context_input) {
  // 最多列這麼多個讀法（只打一個聲母時，那個聲母的音節加聲調有幾十個）
  const size_t kMax = 32;
  // 排順序時每種長度的詞條最多看這麼多個（照比重由大到小來的）
  const size_t kScan = 256;
  if (first.start() != start_ || first.code().empty() ||
      first.end() <= start_)
    return string();
  vector<PathEdge> path;
  if (!FindPath(first.code(), 0, first.end() - start_, &path))
    return string();
  const auto& graph = syllable_graph_;
  for (const PathEdge& e : path) {
    auto from = graph.edges.find(e.start);
    if (from == graph.edges.end())
      continue;
    auto to = from->second.find(e.end);
    if (to == from->second.end())
      continue;
    // 這一段按鍵可以是哪些音節：容錯修出來的不算（那是猜打錯鍵，不是這幾個鍵的讀法），
    // 只有「完整音節沒打聲調」補上聲調的那幾個算（ㄋㄧ 可以是 ㄋㄧˇ、ㄋㄧˊ…）
    hash_set<SyllableId> ids;
    for (const auto& spelling : to->second) {
      if (!spelling.second.is_correction ||
          graph.weak_untoned.count(
              std::make_tuple(e.start, e.end, spelling.first)))
        ids.insert(spelling.first);
    }
    ids.insert(e.id);
    if (ids.size() < 2)
      continue;
    // 這段按鍵剛好是這個候選那個讀法的完整拼法（ㄕˋ 打 ㄕ＋ˋ，同時也是 ㄕㄤˋ 這些的簡拼）：算定下來了，
    // 不然點了「ㄕˋ」之後這一欄還停在同一個音節
    if (input_.compare(e.start, e.end - e.start,
                       translator_->NormalSpelling(e.id)) == 0)
      continue;
    // 每個讀法在這個位置起頭的詞（學習紀錄、詞典）裡最好的比重
    hash_map<SyllableId, double> best;
    auto scan = [&](auto collector) {
      if (!collector)
        return;
      for (auto& same_end : *collector) {
        for (size_t n = 0; n < kScan && !same_end.second.exhausted(); ++n) {
          auto entry = same_end.second.Peek();
          if (entry && !entry->code.empty() && ids.count(entry->code.front())) {
            auto found = best.find(entry->code.front());
            if (found == best.end())
              best[entry->code.front()] = entry->weight;
            else if (entry->weight > found->second)
              found->second = entry->weight;
          }
          if (!same_end.second.Next())
            break;
        }
      }
    };
    if (UserDictionary* user_dict = translator_->user_dict()) {
      if (user_dict->loaded())
        scan(user_dict->Lookup(graph, e.start,
                               translator_->max_user_phrase_syllables()));
    }
    if (Dictionary* dict = translator_->dict()) {
      if (dict->loaded())
        scan(dict->Lookup(graph, e.start, &translator_->blacklist()));
    }
    vector<pair<double, SyllableId>> ranked;
    for (const auto& b : best) {
      if (b.first != e.id)
        ranked.push_back({-b.second, b.first});
    }
    // 比重一樣時照音節編號，每次順序都一樣
    std::sort(ranked.begin(), ranked.end());
    vector<SyllableId> order{e.id};
    for (const auto& r : ranked)
      order.push_back(r.second);
    string lines;
    size_t count = 0;
    for (SyllableId id : order) {
      if (count >= kMax)
        break;
      const string text = translator_->SyllableText(id);
      const string& spelling = translator_->NormalSpelling(id);
      // 英文的假音節（ㄇ~）不是讀音
      if (text.empty() || spelling.empty() || text.find('~') != string::npos)
        continue;
      lines += "\n" + text + "\t" + spelling;
      ++count;
    }
    // 只列得出一個就不用選，看下一個音節
    if (count < 2)
      continue;
    return std::to_string(start_ + e.start) + "\t" +
           std::to_string(start_ + e.end) + "\t" + context_input + lines;
  }
  return string();
}

void ScriptSyllabifier::CountSpellingTypes(const Phrase& phrase,
                                           int* normal,
                                           int* other) const {
  if (phrase.start() < start_ || phrase.end() < phrase.start())
    return;
  an<Table> table;
  Prism* prism = nullptr;
  if (translator_->dict()) {
    table = translator_->dict()->primary_table();
    prism = translator_->dict()->prism().get();
  }
  // 罕用黏合音節改成簡拼類型的邊：那段按鍵（去掉分隔鍵）就是清單裡的正常拼法
  const hash_set<SyllableId>* glue = translator_->glue_spellings();
  const string& delimiters = translator_->delimiters();
  auto is_glue = [&](size_t current_pos, size_t next_pos) {
    if (!glue || !prism)
      return false;
    string keys;
    for (size_t i = current_pos; i < next_pos && i < input_.length(); ++i) {
      if (delimiters.find(input_[i]) == string::npos)
        keys += input_[i];
    }
    int id = -1;
    return prism->GetValue(keys, &id) && glue->find(id) != glue->end();
  };
  vector<PathEdge> path;
  if (!FindPath(phrase.code(), phrase.start() - start_, phrase.end() - start_,
                &path))
    return;
  for (const auto& e : path) {
    // 英文字母的假音節（注音＋~）不算
    if (table) {
      string syllable = table->GetSyllableById(e.id);
      if (syllable.empty() || syllable.back() == '~')
        continue;
    }
    if (e.props->type == kNormalSpelling ||
        (e.props->type == kAbbreviation && is_glue(e.start, e.end)))
      ++*normal;
    else
      ++*other;
  }
}

size_t ScriptSyllabifier::BuildSyllableGraph(Prism& prism) {
  ++build_count_;
  // 蓬萊：手機前端傳了觸控時，按鍵模型照每一鍵按下去的位置算（這段輸入要跟整串輸入對得上）
  const vector<string>* touches = nullptr;
  if (Context* ctx = translator_->input_context()) {
    const string& all = ctx->input();
    if (start_ <= all.size() && all.compare(start_, input_.size(), input_) == 0 &&
        ctx->touches().size() == all.size())
      touches = &ctx->touches();
  }
  TouchScope touch_scope(touches, start_,
                         touches && translator_->typing_style() == "full");
  syllable_graph_.locked.clear();
  const size_t consumed = (size_t)syllabifier_.BuildSyllableGraph(
      input_, prism, &syllable_graph_);
  ApplyReadingLocks();
  return consumed;
}

// 蓬萊（0101）：鎖住讀音。手機的展開候選面板點了一個讀音候選，前端把那一段輸入換成完整的拼法，同時把
// 「起點\t終點\t那段按鍵」（輸入的位置，一行一個）寫進 property penglai_reading_locks。這裡照著修音節圖：
// 那一段只留照打的正常拼法（按鍵模型的容錯、「聲母＋聲調」當簡拼的展開都拿掉），跨過那一段或落在裡面的邊
// 也拿掉，所以那個位置一定是那個讀音。按鍵對不上（刪過、改過）的那一行不算。沒設這個屬性時什麼都不做
void ScriptSyllabifier::ApplyReadingLocks() {
  Context* ctx = translator_->input_context();
  if (!ctx)
    return;
  const string locks = ctx->get_property("penglai_reading_locks");
  if (locks.empty())
    return;
  bool changed = false;
  std::istringstream lines(locks);
  string line;
  while (std::getline(lines, line)) {
    const size_t tab1 = line.find('\t');
    const size_t tab2 =
        tab1 == string::npos ? string::npos : line.find('\t', tab1 + 1);
    if (tab2 == string::npos)
      continue;
    size_t lock_start = 0;
    size_t lock_end = 0;
    try {
      lock_start = std::stoul(line.substr(0, tab1));
      lock_end = std::stoul(line.substr(tab1 + 1, tab2 - tab1 - 1));
    } catch (...) {
      continue;
    }
    const string text = line.substr(tab2 + 1);
    if (lock_start < start_ || lock_end <= lock_start)
      continue;
    const size_t s = lock_start - start_;
    const size_t e = lock_end - start_;
    if (e > input_.length() || text.length() != e - s ||
        input_.compare(s, e - s, text) != 0)
      continue;
    auto from = syllable_graph_.edges.find(s);
    if (from == syllable_graph_.edges.end())
      continue;
    auto to = from->second.find(e);
    if (to == from->second.end())
      continue;
    auto exact = [](const EdgeProperties& props) {
      return props.type == kNormalSpelling && !props.is_correction;
    };
    if (std::none_of(to->second.begin(), to->second.end(),
                     [&](const auto& x) { return exact(x.second); }))
      continue;
    for (auto it = to->second.begin(); it != to->second.end();) {
      if (exact(it->second))
        ++it;
      else
        it = to->second.erase(it);
    }
    for (auto a = syllable_graph_.edges.begin();
         a != syllable_graph_.edges.end();) {
      if (a->first < e) {
        for (auto b = a->second.begin(); b != a->second.end();) {
          if (b->first > s && !(a->first == s && b->first == e))
            b = a->second.erase(b);
          else
            ++b;
        }
      }
      if (a->second.empty())
        a = syllable_graph_.edges.erase(a);
      else
        ++a;
    }
    syllable_graph_.locked.insert(s);
    changed = true;
  }
  if (changed)
    syllabifier_.Retranspose(&syllable_graph_);
}

bool ScriptSyllabifier::IsCorrection(const Code& code,
                                     size_t code_length) const {
  vector<PathEdge> path;
  FindPath(code, 0, code_length, &path);
  return std::any_of(path.begin(), path.end(), [](const PathEdge& e) {
    return e.props->is_correction;
  });
}

bool ScriptSyllabifier::UsesWeak(const Code& code,
                                 size_t start,
                                 size_t end,
                                 bool untoned_only) const {
  const auto& weak =
      untoned_only ? syllable_graph_.weak_untoned : syllable_graph_.weak;
  vector<PathEdge> path;
  if (weak.empty() || !FindPath(code, start, end, &path))
    return false;
  return std::any_of(path.begin(), path.end(), [&](const PathEdge& e) {
    return weak.count(std::make_tuple(e.start, e.end, e.id)) > 0;
  });
}

string ScriptSyllabifier::GetPreeditString(const Phrase& cand) const {
  vector<PathEdge> path;
  if (!FindPath(cand.matching_code(), cand.start() - start_,
                cand.end() - start_, &path))
    return string();
  const auto& delimiters = translator_->delimiters();
  string output;
  for (const auto& e : path) {
    if (!output.empty() && delimiters.find(output.back()) == string::npos)
      output += delimiters.at(0);
    output += input_.substr(e.start, e.end - e.start);
  }
  return translator_->FormatPreedit(output);
}

string ScriptSyllabifier::GetOriginalSpelling(const Phrase& cand) const {
  if (translator_ &&
      static_cast<int>(cand.code().size()) <= translator_->spelling_hints()) {
    return translator_->Spell(cand.code());
  }
  return string();
}

template <class Ptr, class Iter>
static bool has_exact_match_phrase(Ptr ptr, Iter iter, size_t consumed) {
  return ptr && iter->first == consumed && !iter->second.exhausted() &&
         iter->second.Peek()->IsExactMatch();
}

// ScriptTranslation implementation

bool ScriptTranslation::Evaluate(Dictionary* dict, UserDictionary* user_dict) {
  size_t consumed = syllabifier_->BuildSyllableGraph(*dict->prism());
  const auto& syllable_graph = syllabifier_->syllable_graph();
  bool predict_word = translator_->enable_word_completion() &&
                      start_ + consumed == end_of_input_;

  phrase_ =
      dict->Lookup(syllable_graph, 0, &translator_->blacklist(), predict_word);
  if (user_dict) {
    const size_t kUnlimitedDepth = 0;
    const size_t kNumSyllablesToPredictWord = 4;
    user_phrase_ =
        user_dict->Lookup(syllable_graph, 0, kUnlimitedDepth,
                          predict_word ? kNumSyllablesToPredictWord : 0);
  }
  if (!phrase_ && !user_phrase_)
    return false;

  // 蓬萊：學習紀錄裡沒打聲調的模糊音建議排到同長度照打的學習紀錄後面：學過的建議（佛振）還是比詞典詞前面，
  // 但不搶照打的學習紀錄（只打首注音的 ㄓ ㄨㄣ ㄉㄜ˙ 是「中文的」，不是學過的「中的」）
  if (user_phrase_ && corrector_ && corrector_->Scored() &&
      !syllable_graph.weak_untoned.empty()) {
    for (auto& x : *user_phrase_) {
      const size_t len = x.first;
      x.second.StablePartitionRemaining([&](const an<DictEntry>& e) {
        return syllabifier_->UsesWeak(e->code, 0, len, true);
      });
    }
  }
  if (phrase_)
    phrase_iter_ = phrase_->rbegin();
  if (user_phrase_)
    user_phrase_iter_ = user_phrase_->rbegin();
  if (user_phrase_ && translator_->recent_phrase_max() > 0)
    PickRecentPhrases(user_dict);

  // 整段剛好的詞排第一個的（詞典、學習紀錄各一個），是不是容錯來的；不是容錯的才算可靠
  const bool sys_top = has_exact_match_phrase(phrase_, phrase_iter_, consumed);
  const bool user_top =
      has_exact_match_phrase(user_phrase_, user_phrase_iter_, consumed);
  const bool sys_top_correction =
      sys_top && syllabifier_->IsCorrection(
                     phrase_iter_->second.Peek()->code, consumed);
  const bool user_top_correction =
      user_top && syllabifier_->IsCorrection(
                      user_phrase_iter_->second.Peek()->code, consumed);
  bool has_reliable_phrase = sys_top && !sys_top_correction;
  bool has_reliable_user_phrase = user_top && !user_top_correction;

  // 蓬萊：按鍵模型。整段剛好的詞排第一個是容錯來的，但同樣長度裡還有照打的詞：照打的算可靠（不先出整句），
  // 第一個候選出照打的，容錯的往後挪（Google 的「容錯要贏過照打的」，這裡照打是詞典詞時容錯不搶第一）
  if (corrector_ && corrector_->Scored() &&
      (sys_top_correction || user_top_correction)) {
    bool sys_exact = phrase_ && phrase_iter_ != phrase_->rend() &&
                     phrase_iter_->first == consumed &&
                     phrase_iter_->second.AnyRemainingCode(
                         [&](const Code& code, bool predictive) {
                           return !predictive &&
                                  !syllabifier_->IsCorrection(code, consumed);
                         });
    bool user_exact = false;
    if (user_phrase_ && user_phrase_iter_ != user_phrase_->rend() &&
        user_phrase_iter_->first == consumed) {
      user_phrase_iter_->second.ForEachRemaining([&](const an<DictEntry>& e) {
        if (!user_exact && e->IsExactMatch() &&
            !syllabifier_->IsCorrection(e->code, consumed))
          user_exact = true;
      });
    }
    if ((sys_exact || user_exact) && !has_reliable_phrase &&
        !has_reliable_user_phrase) {
      has_reliable_phrase = sys_exact;
      has_reliable_user_phrase = user_exact;
      hold_corrections_ = true;
    }
  }

  bool has_at_least_two_syllables = syllable_graph.edges.size() >= 2;
  auto make_sentences = [&] {
    if (max_sentences_ > 1) {
      sentences_ = MakeSentences(dict, user_dict);
    } else if (max_sentences_) {
      sentences_.clear();
      if (auto sentence = MakeSentence(dict, user_dict))
        sentences_.push_back(sentence);
    }
  };
  // make sentences when there is no exact-matching phrase candidate
  if (has_at_least_two_syllables && !has_reliable_phrase &&
      !has_reliable_user_phrase) {
    make_sentences();
    if (corrector_ && corrector_->Scored() && !sentences_.empty())
      PlaceCorrectionHead(consumed);
  }
  if (translator_->english_lexicon())
    MakeEnglishCandidates(dict, user_dict);
  // 蓬萊 4D：整段剛好有一個詞的短輸入也組整句（英文判斷之後才組，判斷照原本的讀法比）
  if (has_at_least_two_syllables && max_sentences_ > 0 && sentences_.empty() &&
      (has_reliable_phrase || has_reliable_user_phrase) && WantShortSentence()) {
    make_sentences();
    if (!sentences_.empty())
      PlaceShortSentence(has_reliable_user_phrase);
  }

  return !CheckEmpty();
}

bool ScriptTranslation::Next() {
  if (!exhausted() && candidate_source_ == kUninitialized)
    PrepareCandidate();
  const bool english_popped =
      candidate_source_ == kEnglish || candidate_source_ == kEnglishLate;
  do {
    if (exhausted())
      return false;
    if (candidate_source_ == kUninitialized) {
      PrepareCandidate();  // to determine candidate_source_
    }
    switch (candidate_source_) {
      case kUninitialized:
        break;
      case kSentence:
        if (!sentences_.empty())
          sentences_.pop_front();
        break;
      case kEnglish:
        if (!english_.empty())
          english_.pop_front();
        break;
      case kEnglishLate:
        if (!english_late_.empty())
          english_late_.pop_front();
        break;
      case kRecent:
        ++recent_index_;
        break;
      case kDeferred:
        if (!deferred_.empty())
          deferred_.pop_front();
        break;
      case kHeld:
        if (!held_.empty())
          held_.pop_front();
        break;
      case kUserPhrase: {
        UserDictEntryIterator& uter(user_phrase_iter_->second);
        // 蓬萊：第一個候選本來就是最近打過的詞（前面沒有整句、整段剛好的詞），之後不再拉一次
        if (candidate_ && recent_set_.erase(&candidate_->entry())) {
          for (auto it = recent_.begin(); it != recent_.end(); ++it) {
            if (it->first.get() == &candidate_->entry()) {
              recent_.erase(it);
              break;
            }
          }
        }
        if (!uter.Next()) {
          ++user_phrase_iter_;
        }
      } break;
      case kSysPhrase: {
        DictEntryIterator& iter(phrase_iter_->second);
        if (!iter.Next()) {
          ++phrase_iter_;
        }
      } break;
    }
    // 蓬萊：出了一個蓋不住整段、三個音節以上的詞，那個長度的名額少一個（同一個詞不同讀音只算一次：
    // 「是一種」的 一 有好幾個聲調，後面的 DistinctTranslation 只留第一個）
    if ((candidate_source_ == kUserPhrase || candidate_source_ == kSysPhrase) &&
        candidate_ && candidate_->code().size() >= 3 &&
        candidate_->end() < end_of_input_ &&
        quota_texts_.insert(candidate_->text()).second)
      ++quota_used_[candidate_->code().size()];
    candidate_.reset();
    candidate_source_ = kUninitialized;
    // 蓬萊：按鍵模型不限容錯候選的個數（這段會在 candidate_index_ 加一之前先備下一個候選，
    // 照位置判斷的規則（長詞名額、收著的容錯詞）會差一格）
    if (enable_correction_ && !scored_correction_) {
      // populate next candidate and skip it if it's a correction beyond max
      // numbers.
      if (!PrepareCandidate()) {
        break;
      }
    }
  } while (enable_correction_ && !scored_correction_ &&
           syllabifier_->IsCorrection(candidate_->code(),
                                      candidate_->end() - start_) &&
           // limit the number of correction candidates
           ++correction_count_ > max_corrections_);
  if (!CheckEmpty()) {
    ++candidate_index_;
    if (!english_popped)
      ++chinese_index_;
    english_first_ = false;
    return true;
  }
  return false;
}

an<Candidate> ScriptTranslation::Peek() {
  if (candidate_source_ == kUninitialized && !PrepareCandidate()) {
    return nullptr;
  }
  Decorate(candidate_, candidate_source_ != kEnglish &&
                           candidate_source_ != kEnglishLate);
  return candidate_;
}

void ScriptTranslation::Decorate(const an<Phrase>& candidate, bool chinese) {
  if (candidate->preedit().empty()) {
    candidate->set_preedit(syllabifier_->GetPreeditString(*candidate));
  }
  // 蓬萊：按鍵模型修過的詞，註解寫上修成的讀音（照打的人看得出這個詞是改過的、改成什麼）；
  // 修的那段是沒打聲調的模糊音建議時另外標起來（外掛的 Voco 重排不讓它參加）
  if (corrector_ && corrector_->Scored()) {
    const auto& phrase = candidate;
    // 整句沒有 correction 旗標：照整句的碼在音節圖上找一次路徑，有修過的音節就算
    bool corrected = phrase->correction();
    if (!corrected && As<Sentence>(candidate))
      corrected = syllabifier_->IsCorrection(phrase->code(),
                                             phrase->end() - phrase->start());
    if (corrected) {
      if (phrase->start() == start_)
        phrase->set_untoned_correction(syllabifier_->UsesWeak(
            phrase->code(), 0, phrase->end() - phrase->start(), true));
      if (candidate->comment().empty() && corrector_->ShowReading()) {
        auto reading = translator_->Reading(phrase->code());
        if (!reading.empty())
          candidate->set_comment(reading);
      }
    }
  }
  if (candidate->comment().empty()) {
    auto spelling = syllabifier_->GetOriginalSpelling(*candidate);
    if (!spelling.empty() && (translator_->always_show_comments() ||
                              spelling != candidate->preedit())) {
      candidate->set_comment(/*quote_left + */ spelling /* + quote_right*/);
    }
  }
  if (chinese)
    candidate->set_syllabifier(syllabifier_);
}

vector<an<Phrase>> ScriptTranslation::HeadPhrases(const Sentence& sentence,
                                                  size_t count) {
  vector<an<Phrase>> head;
  if (count == 0 || sentence.size() < 2 || sentence.start() != start_)
    return head;
  // 每個長度往下最多看這麼多個詞條（學習紀錄、詞典各算各的）
  const int kScan = 64;
  // 前段的詞最多這麼多個音節：學過的長句常常整段是一個詞條，排在整句後面跟整句幾乎一樣，沒有用
  const size_t kMaxSyllables = 4;
  auto usable = [&](const an<DictEntry>& entry, size_t length) {
    return entry && !entry->IsPredictiveMatch() &&
           !(corrector_ && syllabifier_->IsCorrection(entry->code, length));
  };
  // 這個長度的詞條照平常的順序（學習紀錄、詞典）逐一交給 f，f 回 false 就停；只讀
  auto each = [&](size_t length,
                  const function<bool(const an<DictEntry>&, bool)>& f) {
    bool more = true;
    if (user_phrase_) {
      auto found = user_phrase_->find(length);
      if (found != user_phrase_->end()) {
        int seen = 0;
        found->second.ForEachRemaining([&](const an<DictEntry>& entry) {
          if (more && seen++ < kScan)
            more = !usable(entry, length) || f(entry, true);
        });
      }
    }
    if (more && phrase_) {
      auto found = phrase_->find(length);
      if (found != phrase_->end()) {
        DictEntryIterator iter = found->second.Fork();
        for (int i = 0; more && i < kScan && !iter.exhausted();
             ++i, iter.Next()) {
          auto entry = iter.Peek();
          more = !usable(entry, length) || f(entry, false);
        }
      }
    }
  };
  size_t length = sentence.word_lengths().front();
  string first = sentence.components().front().text;
  if (sentence.components().front().code.size() > kMaxSyllables) {
    // 整句的第一個詞太長：改取整句開頭最長、kMaxSyllables 個音節以內的詞
    set<size_t> lengths;
    if (user_phrase_)
      for (const auto& y : *user_phrase_)
        lengths.insert(y.first);
    if (phrase_)
      for (const auto& y : *phrase_)
        lengths.insert(y.first);
    const string& text = sentence.text();
    size_t shorter = 0;
    for (auto it = lengths.rbegin(); it != lengths.rend() && !shorter; ++it) {
      if (*it >= length)
        continue;
      each(*it, [&](const an<DictEntry>& entry, bool) {
        if (entry->code.size() > kMaxSyllables ||
            text.compare(0, entry->text.size(), entry->text) != 0)
          return true;
        shorter = *it;
        first = entry->text;
        return false;
      });
    }
    if (!shorter)
      return head;
    length = shorter;
  }
  if (length == 0 || length >= end_of_input_ - start_)
    return head;
  bool has_first = false;
  set<string> texts;
  each(length, [&](const an<DictEntry>& entry, bool user) {
    if (entry->code.size() > kMaxSyllables ||
        !texts.insert(entry->text).second)
      return true;
    const bool is_first = entry->text == first;
    // 整句開頭的那個詞一定要有位置：其他的先佔 count − 1 個
    if (!is_first && head.size() + (has_first ? 0 : 1) >= count)
      return true;
    auto phrase = MakePhrase(entry, length, user);
    Decorate(phrase, true);
    if (is_first) {
      head.insert(head.begin(), phrase);
      has_first = true;
    } else {
      head.push_back(phrase);
    }
    return !has_first || head.size() < count;
  });
  return head;
}

static bool always_true() {
  return true;
}

template <typename T>
inline static bool prefer_user_phrase(
    T user_phrase_weight,
    T sys_phrase_weight,
    function<bool()> compare_on_tie = always_true) {
  return user_phrase_weight > sys_phrase_weight ||
         (user_phrase_weight == sys_phrase_weight && compare_on_tie());
}

bool ScriptTranslation::PrepareCandidate() {
iter_incremented:
  if (exhausted()) {
    candidate_source_ = kUninitialized;
    candidate_ = nullptr;
    return false;
  }
  // 蓬萊：英文句排在第 english_position 個（前面有 english_position − 1 個中文候選）；
  // 判斷說英文句比較通順時第一句排第一；後面沒有別的候選時直接出
  if (!english_.empty() &&
      ((english_first_ && candidate_index_ == 0) ||
       static_cast<int>(chinese_index_) + 1 >=
           translator_->english_position() ||
       (sentences_.empty() && PhrasesExhausted()))) {
    candidate_source_ = kEnglish;
    candidate_ = english_.front();
    return true;
  }
  if (!english_late_.empty() &&
      (static_cast<int>(chinese_index_) + 1 >=
           translator_->english_letter_position() ||
       (sentences_.empty() && PhrasesExhausted()))) {
    candidate_source_ = kEnglishLate;
    candidate_ = english_late_.front();
    return true;
  }
  // 蓬萊：收著的容錯詞接在第一個候選後面
  if (!held_.empty() && candidate_index_ >= held_at_) {
    const auto& d = held_.front();
    candidate_source_ = kHeld;
    candidate_ = MakePhrase(d.entry, d.code_length, d.user);
    return true;
  }
  if (!sentences_.empty() && candidate_index_ >= sentence_from_) {
    candidate_source_ = kSentence;
    candidate_ = sentences_[0];
    return true;
  }
  // 蓬萊：學習紀錄裡最近打過的詞接在整句、整段剛好的詞後面
  if (recent_index_ < recent_.size() && HeadDone()) {
    const auto& r = recent_[recent_index_];
    candidate_source_ = kRecent;
    candidate_ = MakePhrase(r.first, r.second, true);
    return true;
  }
  const size_t full_code_length = end_of_input_ - start_;
  const int quota = translator_->long_phrase_quota();
  // 蓬萊：這個詞要先收著（蓋不住整段、三個音節以上、那個長度出到名額了；第一個候選不收）
  auto over_quota = [&](const an<DictEntry>& entry, size_t code_length) {
    if (quota <= 0 || candidate_index_ == 0 ||
        code_length >= full_code_length || entry->code.size() < 3 ||
        quota_texts_.count(entry->text))
      return false;
    auto used = quota_used_.find(entry->code.size());
    return used != quota_used_.end() && used->second >= quota;
  };
  // 蓬萊：輪到這個詞時先收著，不出：按鍵模型在整段照打就有詞典詞時，第一個候選要是照打的，排在它前面的容錯詞
  // 收到 held_（第一個候選之後出）；超過名額的長詞收到 deferred_（最後出）
  auto set_aside = [&](const an<DictEntry>& entry, size_t code_length,
                       bool user) {
    if (hold_corrections_ && candidate_index_ == 0 &&
        code_length == full_code_length &&
        syllabifier_->IsCorrection(entry->code, code_length)) {
      held_.push_back({entry, code_length, user});
      return true;
    }
    if (over_quota(entry, code_length)) {
      deferred_.push_back({entry, code_length, user});
      return true;
    }
    return false;
  };
  // 蓬萊：沒打聲調的模糊音建議（照打合法時修過的詞）排在學習紀錄最前面時，先收著最後出。不收的話，下面
  // 「用戶詞爲糾錯結果就免去優先權」會讓後面照打的學習紀錄（只打首注音的 ㄗ ㄨ 做完、在我）讓給詞典詞，
  // 沒顯示的建議改了照打的順序。有打聲調的照舊（學過的修正詞照原本的規則排）
  while (corrector_ && corrector_->Scored() && !syllabifier_->syllable_graph().weak_untoned.empty() &&
         user_phrase_ && user_phrase_iter_ != user_phrase_->rend()) {
    UserDictEntryIterator& uter = user_phrase_iter_->second;
    if (uter.exhausted()) {
      ++user_phrase_iter_;
      continue;
    }
    const auto& entry = uter.Peek();
    const size_t len = user_phrase_iter_->first;
    // 學過的詞（送出過、兩個音節以上）照學習紀錄排，不收著：佛振打過一次，下次 ㄈㄡ ㄓㄣ 就照學習紀錄往前
    if (!syllabifier_->UsesWeak(entry->code, 0, len, true) ||
        LearnedSuggestion(*entry))
      break;
    deferred_.push_back({entry, len, true});
    if (!uter.Next())
      ++user_phrase_iter_;
  }
  size_t user_phrase_code_length = 0;
  if (user_phrase_ && user_phrase_iter_ != user_phrase_->rend()) {
    user_phrase_code_length = user_phrase_iter_->first;
  }
  size_t phrase_code_length = 0;
  if (phrase_ && phrase_iter_ != phrase_->rend()) {
    phrase_code_length = phrase_iter_->first;
  }
  if (user_phrase_code_length > 0 &&
      prefer_user_phrase(
          user_phrase_code_length, phrase_code_length,
          // 編碼長度相同時, 用戶詞優先
          [this, full_code_length, phrase_code_length]() {
            UserDictEntryIterator& uter = user_phrase_iter_->second;
            DictEntryIterator& iter = phrase_iter_->second;
            // 但若用戶詞爲糾錯結果, 則免去優先權, 回歸權重比較
            bool user_is_correction = syllabifier_->IsCorrection(
                uter.Peek()->code, phrase_code_length);
            if (user_is_correction) {
              // 因對糾錯候選施加了較大懲罰, 通常結果爲 系統原文 > 用戶糾錯
              // 兩者皆糾錯時, 用戶詞的動態權重有助達成 用戶糾錯 > 系統糾錯
              return uter.Peek()->weight >= iter.Peek()->weight;
            }
            // 長詞聯想之前須至少出一個嚴格匹配的候選
            // 故確定首選之際, 系統嚴格匹配 > 用戶長詞聯想
            const int kNumExactMatchOnTop = 1;
            return candidate_index_ >= kNumExactMatchOnTop ||
                   prefer_user_phrase(
                       has_exact_match_phrase(user_phrase_, user_phrase_iter_,
                                              full_code_length),
                       has_exact_match_phrase(phrase_, phrase_iter_,
                                              full_code_length));
          })) {
    UserDictEntryIterator& uter = user_phrase_iter_->second;
    const auto& entry = uter.Peek();
    // 蓬萊：已經拉到前面的最近打過的詞跳過
    if ((candidate_index_ > 0 && recent_set_.count(entry.get())) ||
        set_aside(entry, user_phrase_code_length, true)) {
      if (!uter.Next())
        ++user_phrase_iter_;
      goto iter_incremented;
    }
    candidate_source_ = kUserPhrase;
    candidate_ = MakePhrase(entry, user_phrase_code_length, true);
    return true;
  } else if (phrase_code_length > 0) {
    DictEntryIterator& iter = phrase_iter_->second;
    if (iter.exhausted()) {
      ++phrase_iter_;
      goto iter_incremented;
    }
    const auto& entry = iter.Peek();
    if (set_aside(entry, phrase_code_length, false)) {
      if (!iter.Next())
        ++phrase_iter_;
      goto iter_incremented;
    }
    candidate_source_ = kSysPhrase;
    candidate_ = MakePhrase(entry, phrase_code_length, false);
    return true;
  } else if (!sentences_.empty()) {
    // 蓬萊 4D：詞比整句該排的位置少，詞出完了就出整句
    candidate_source_ = kSentence;
    candidate_ = sentences_[0];
    return true;
  } else if (!deferred_.empty()) {
    // 蓬萊：其他詞都出完了，出收著的長詞
    const auto& d = deferred_.front();
    candidate_source_ = kDeferred;
    candidate_ = MakePhrase(d.entry, d.code_length, d.user);
    return true;
  } else {
    candidate_source_ = kUninitialized;
    candidate_ = nullptr;
    return false;
  }
}

void ScriptTranslation::PickRecentPhrases(UserDictionary* user_dict) {
  const size_t full_code_length = end_of_input_ - start_;
  const TickCount now = user_dict->tick();
  const int window = translator_->recent_phrase_window();
  vector<pair<an<DictEntry>, size_t>> found;
  for (auto& y : *user_phrase_) {
    // 整段剛好的本來就排在前面
    if (y.first >= full_code_length)
      continue;
    y.second.ForEachRemaining([&](const an<DictEntry>& e) {
      if (e->code.size() < 2 || e->IsPredictiveMatch())
        return;
      TickCount age = now > e->tick ? now - e->tick : 0;
      if (window > 0 && age >= static_cast<TickCount>(window))
        return;
      found.push_back({e, y.first});
    });
  }
  // 新到舊；一樣新的（同一次送出）蓋住比較多鍵的先
  std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
    if (a.first->tick != b.first->tick)
      return a.first->tick > b.first->tick;
    return a.second > b.second;
  });
  set<string> texts;
  for (const auto& f : found) {
    if (static_cast<int>(recent_.size()) >= translator_->recent_phrase_max())
      break;
    if (!texts.insert(f.first->text).second)
      continue;
    recent_.push_back(f);
    recent_set_.insert(f.first.get());
  }
}

bool ScriptTranslation::WantShortSentence() const {
  const int lo = translator_->short_sentence_min();
  const int hi = translator_->short_sentence_max();
  if (hi <= 0 || hi < lo)
    return false;
  const auto& graph = syllabifier_->syllable_graph();
  const size_t total = graph.interpreted_length;
  if (total != end_of_input_ - start_)
    return false;
  // 整段都是正常拼法（vertices 記到那個位置最好的拼法類型；正常拼法的路走得到結尾時，簡拼的邊已經刪掉了）
  auto end_type = graph.vertices.find(total);
  if (!translator_->short_sentence_full_spelling() &&
      (end_type == graph.vertices.end() || end_type->second < kAbbreviation))
    return false;
  // 音節最多的切法有幾個音節
  map<size_t, int> most;
  most[0] = 0;
  for (const auto& start : graph.edges) {
    auto from = most.find(start.first);
    if (from == most.end())
      continue;
    for (const auto& end : start.second) {
      int& n = most[end.first];
      n = (std::max)(n, from->second + 1);
    }
  }
  auto found = most.find(total);
  return found != most.end() && found->second >= lo && found->second <= hi;
}

void ScriptTranslation::PlaceShortSentence(bool has_user_head) {
  // 只留最好的一句；跟本來的第一候選（整段剛好的詞，學習紀錄的優先）同字就不出
  sentences_.resize(1);
  const auto& sentence = sentences_.front();
  an<DictEntry> head;
  if (has_user_head && user_phrase_ && user_phrase_iter_ != user_phrase_->rend())
    head = user_phrase_iter_->second.Peek();
  if (!head && phrase_ && phrase_iter_ != phrase_->rend())
    head = phrase_iter_->second.Peek();
  if (!head || head->text == sentence->text()) {
    sentences_.clear();
    return;
  }
  const string context = translator_->GetPrecedingText(start_);
  const double head_score = poet_->Evaluate(context, *head, true);
  if (ScriptTranslation::PreferSplit(head_score, sentence->weight(),
                                     translator_->short_sentence_penalty())) {
    sentence_from_ = 0;
    return;
  }
  const int position = translator_->short_sentence_position();
  if (position <= 0) {
    sentences_.clear();
    return;
  }
  sentence_from_ = static_cast<size_t>(position - 1);
}

// 蓬萊：學過的建議詞（學習紀錄裡送出過、兩個音節以上）。單音節不算：ㄗㄨ 修成 ㄓㄨ 的「住」平常就常打，
// 只打首注音的 ㄗ ㄨ（做完）會被它換掉
bool ScriptTranslation::LearnedSuggestion(const DictEntry& entry) const {
  return entry.commit_count > 0 && entry.code.size() >= 2;
}

void ScriptTranslation::PlaceCorrectionHead(size_t consumed) {
  an<DictEntry> head;
  bool user_head = false;
  if (user_phrase_ && user_phrase_iter_ != user_phrase_->rend() &&
      user_phrase_iter_->first == consumed && !user_phrase_iter_->second.exhausted()) {
    head = user_phrase_iter_->second.Peek();
    user_head = true;
  }
  if (phrase_ && phrase_iter_ != phrase_->rend() &&
      phrase_iter_->first == consumed && !phrase_iter_->second.exhausted()) {
    auto p = phrase_iter_->second.Peek();
    // 學過的建議詞（學習紀錄）優先當 head，不跟詞典詞比權重
    const bool keep_user = user_head && LearnedSuggestion(*head) &&
                           syllabifier_->IsCorrection(head->code, consumed);
    if (!keep_user && (!head || p->weight > head->weight)) {
      head = p;
      user_head = false;
    }
  }
  // 只處理容錯來的（照打的整段詞本來就排在前面）
  if (!head || !syllabifier_->IsCorrection(head->code, consumed))
    return;
  if (!head)
    return;
  const string context = translator_->GetPrecedingText(start_);
  double head_score = poet_->Evaluate(context, *head, true);
  // 照打合法的那段換成別的（建議邊）不搶第一
  // 照打合法時的建議：valid_first 關著不搶第一；沒打聲調的模糊音建議（只打首注音也可能長這樣：ㄨㄛ ㄗ ㄚ
  // 是「我在啊」）不管 valid_first 都不搶第一。學過的（學習紀錄送出過、兩個音節以上）照分數排，可以第一
  // （Jason 11/6：學習紀錄優先）
  const bool learned = user_head && LearnedSuggestion(*head);
  const bool weak =
      !learned && syllabifier_->UsesWeak(head->code, 0, consumed) &&
      (!corrector_->ValidFirst() ||
       syllabifier_->UsesWeak(head->code, 0, consumed, true));
  // 學過的建議詞：照打合法的扣分（ValidPenalty，打字的人多半要照打的）不算，學過就表示他要的是這個
  if (learned && syllabifier_->UsesWeak(head->code, 0, consumed) &&
      std::isfinite(corrector_->ValidPenalty()))
    head_score -= corrector_->ValidPenalty();
  if (!weak && head_score >= sentences_.front()->weight()) {
    sentence_from_ = 1;
    return;
  }
  // 沒贏：排第二（第一句整句後面），當建議
  bool user = user_head;
  held_.push_back({head, consumed, user});
  held_at_ = 1;
  if (user) {
    if (!user_phrase_iter_->second.Next())
      ++user_phrase_iter_;
  } else {
    if (!phrase_iter_->second.Next())
      ++phrase_iter_;
  }
}

bool ScriptTranslation::HeadDone() const {
  // 第一個候選照原本的
  if (candidate_index_ == 0)
    return false;
  const size_t full_code_length = end_of_input_ - start_;
  size_t next = 0;
  if (user_phrase_ && user_phrase_iter_ != user_phrase_->rend())
    next = (std::max)(next, user_phrase_iter_->first);
  if (phrase_ && phrase_iter_ != phrase_->rend())
    next = (std::max)(next, phrase_iter_->first);
  return next < full_code_length;
}

an<Phrase> ScriptTranslation::MakePhrase(const an<DictEntry>& entry,
                                         size_t code_length,
                                         bool user) const {
  auto phrase = New<Phrase>(
      translator_->language(),
      entry->IsPredictiveMatch() ? "completion"
                                 : (user ? "user_phrase" : "phrase"),
      start_, start_ + code_length, entry);
  phrase->set_quality(std::exp(entry->weight) + translator_->initial_quality() +
                      (entry->quality_len / (end_of_input_ - start_)));
  if (corrector_ && corrector_->Scored())
    phrase->set_correction(syllabifier_->IsCorrection(entry->code, code_length));
  return phrase;
}

an<Phrase> ScriptTranslation::PeekFirstCandidate() {
  if (candidate_source_ == kUninitialized && !PrepareCandidate())
    return nullptr;
  auto first = candidate_;
  candidate_source_ = kUninitialized;
  candidate_.reset();
  return first;
}

bool ScriptTranslation::PhrasesExhausted() const {
  return (!phrase_ || phrase_iter_ == phrase_->rend()) &&
         (!user_phrase_ || user_phrase_iter_ == user_phrase_->rend());
}

bool ScriptTranslation::CheckEmpty() {
  set_exhausted(PhrasesExhausted() && english_.empty() &&
                english_late_.empty() && deferred_.empty() &&
                recent_index_ >= recent_.size() && sentences_.empty());
  return exhausted();
}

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

const SentenceCacheRow& ScriptTranslation::MainRow(Dictionary* dict,
                                                   UserDictionary* user_dict,
                                                   size_t start_pos) {
  if (row_memo_build_ != syllabifier_->build_count()) {
    row_memo_.clear();
    row_memo_build_ = syllabifier_->build_count();
  }
  auto found = row_memo_.find(start_pos);
  if (found != row_memo_.end())
    return found->second;
  const auto& syllable_graph = syllabifier_->syllable_graph();
  map<int, DictEntryList> same_start_pos;
  size_t watermark = start_pos;
  const bool skip_weak = !syllable_graph.weak.empty();
  if (user_dict) {
    EnrollEntries(same_start_pos,
                  user_dict->Lookup(syllable_graph, start_pos,
                                    translator_->max_user_phrase_syllables(),
                                    0, 0.0, &watermark),
                  start_pos, skip_weak);
  }
  // merge lookup results
  EnrollEntries(same_start_pos,
                dict->Lookup(syllable_graph, start_pos,
                             &translator_->blacklist(), false, 0.0,
                             &watermark),
                start_pos, skip_weak);
  auto& row = row_memo_[start_pos];
  row.entries = New<map<int, DictEntryList>>(std::move(same_start_pos));
  row.watermark = watermark;
  return row;
}

WordGraph ScriptTranslation::LookupWordGraph(
    Dictionary* dict,
    UserDictionary* user_dict,
    map<int, SentenceCacheRow>* rows) {
  const auto& syllable_graph = syllabifier_->syllable_graph();
  // 蓬萊：水位比新舊音節圖第一個不同的位置小的起點沿用上一鍵查到的（SentenceCache）
  SentenceCache* cache = translator_->sentence_cache(dict, user_dict);
  vector<size_t> diverge;
  for (const auto& snapshot : cache->snapshots) {
    diverge.push_back(first_difference(
        snapshot.syllabifier->syllable_graph(), syllable_graph));
  }
  WordGraph graph;
  for (const auto& x : syllable_graph.edges) {
    auto& same_start_pos = graph[x.first];
    const SentenceCache::Row* reusable = nullptr;
    for (size_t i = 0; i < cache->snapshots.size() && !reusable; ++i) {
      const auto& old_rows = cache->snapshots[i].rows;
      auto found = old_rows.find(x.first);
      if (found != old_rows.end() && found->second.watermark < diverge[i])
        reusable = &found->second;
    }
    if (reusable) {
      same_start_pos = *reusable->entries;
      if (rows)
        (*rows)[x.first] = *reusable;
      // 蓬萊：沿用的列對這張圖也成立（水位沒碰到不同處），英文段的最後一段也拿得到
      if (row_memo_build_ != syllabifier_->build_count()) {
        row_memo_.clear();
        row_memo_build_ = syllabifier_->build_count();
      }
      row_memo_.emplace(x.first, *reusable);
      continue;
    }
    const SentenceCacheRow& row = MainRow(dict, user_dict, x.first);
    same_start_pos = *row.entries;
    if (rows)
      (*rows)[x.first] = row;
  }
  return graph;
}

WordGraph ScriptTranslation::PrepareForMakingSentence(
    Dictionary* dict,
    UserDictionary* user_dict) {
  map<int, SentenceCache::Row> rows;
  WordGraph graph = LookupWordGraph(dict, user_dict, &rows);
  SentenceCache* cache = translator_->sentence_cache(dict, user_dict);
  // Poet：在還留著 beam 狀態的快照裡，挑詞條相同的範圍最長的那份。位置 q 的 beam 狀態只看終點 ≤ q 的詞條
  // （起點都 < q），所以終點 ≤ R 的每一格詞條逐欄位都相同時，狀態沿用到 R（R 也不能是上次或這次的結尾，
  // 在 MakeSentences 裡再限）。這幾格換成那份快照的同一批物件：沿用的狀態指著它們，物件要跟著這次的快照活著
  cache->poet_source.reset();
  cache->poet_reuse = -1;
  int best = 0;  // 沿用不到任何位置的不拿（拿走了那份快照就沒有 beam 狀態了）
  SentenceCache::Snapshot* source = nullptr;
  for (auto& snapshot : cache->snapshots) {
    if (!snapshot.poet)
      continue;
    int same_upto = same_entries_upto(snapshot.rows, rows);
    if (same_upto > best) {
      best = same_upto;
      source = &snapshot;
    }
  }
  if (source) {
    cache->poet_source = source->poet;
    cache->poet_reuse = best;
    cache->poet_context = source->poet_context;
    cache->poet_count = source->poet_count;
    cache->poet_total = source->poet_total;
    for (auto& r : rows) {
      if (r.first >= best)
        break;
      auto found = source->rows.find(r.first);
      if (found == source->rows.end() ||
          found->second.entries == r.second.entries)
        continue;
      an<map<int, DictEntryList>> shared;
      for (const auto& y : *found->second.entries) {
        if (y.first > best)
          break;
        const auto& mine = r.second.entries->at(y.first);
        if (mine.size() == y.second.size() &&
            std::equal(mine.begin(), mine.end(), y.second.begin()))
          continue;
        if (!shared)
          shared = New<map<int, DictEntryList>>(*r.second.entries);
        (*shared)[y.first] = y.second;
      }
      if (shared) {
        r.second.entries = shared;
        graph[r.first] = *shared;
      }
    }
    // 拿走：接著算會改到它，原本那份快照不能再拿來沿用 beam 狀態
    for (auto& snapshot : cache->snapshots) {
      if (snapshot.poet == cache->poet_source)
        snapshot.poet.reset();
    }
  }
  SentenceCache::Snapshot snapshot;
  snapshot.syllabifier = syllabifier_;
  snapshot.rows = std::move(rows);
  cache->snapshots.push_front(std::move(snapshot));
  if (cache->snapshots.size() > SentenceCache::kMaxSnapshots)
    cache->snapshots.pop_back();
  return graph;
}

deque<an<Sentence>> ScriptTranslation::MakeSentences(
    Dictionary* dict,
    UserDictionary* user_dict) {
  const auto& syllable_graph = syllabifier_->syllable_graph();
  WordGraph graph = PrepareForMakingSentence(dict, user_dict);
  // 蓬萊：Poet 沿用上一鍵的 beam 狀態到第一個換過的起點，也不能是上一次或這一次的結尾
  SentenceCache* cache = translator_->sentence_cache(dict, user_dict);
  const string preceding_text = translator_->GetPrecedingText(start_);
  const size_t total_length = syllable_graph.interpreted_length;
  an<PoetStates> states = cache->poet_source;
  int reuse = -1;
  if (states && preceding_text == cache->poet_context &&
      max_sentences_ == cache->poet_count) {
    reuse = (std::min)({cache->poet_reuse,
                        static_cast<int>(cache->poet_total) - 1,
                        static_cast<int>(total_length) - 1});
  }
  if (!states)
    states = NewPoetStates();
  cache->poet_source.reset();
  auto sentences = poet_->MakeSentences(
      graph, total_length, preceding_text, max_sentences_,
      sentence_cutoff_threshold_, states.get(), reuse);
  // 這次的快照（PrepareForMakingSentence 剛放在最前面）記下 beam 狀態，給後面的鍵沿用
  if (!cache->snapshots.empty()) {
    auto& snapshot = cache->snapshots.front();
    snapshot.poet = states;
    snapshot.poet_context = preceding_text;
    snapshot.poet_count = max_sentences_;
    snapshot.poet_total = total_length;
  }
  for (auto& sentence : sentences) {
    sentence->Offset(start_);
    sentence->set_syllabifier(syllabifier_);
  }
  return sentences;
}

an<Sentence> ScriptTranslation::MakeSentence(Dictionary* dict,
                                             UserDictionary* user_dict) {
  const auto& syllable_graph = syllabifier_->syllable_graph();
  WordGraph graph = PrepareForMakingSentence(dict, user_dict);
  if (auto sentence =
          poet_->MakeSentence(graph, syllable_graph.interpreted_length,
                              translator_->GetPrecedingText(start_))) {
    sentence->Offset(start_);
    sentence->set_syllabifier(syllabifier_);
    return sentence;
  }
  return nullptr;
}

std::optional<double> ScriptTranslation::ScoreSplit(
    const WordGraph& graph,
    size_t from,
    const an<DictEntry>& first,
    size_t first_end,
    const string& preceding_text) {
  const size_t total = syllabifier_->syllable_graph().interpreted_length;
  if (!first || first_end <= from || first_end > total)
    return std::nullopt;
  // 第一個詞就到結尾：Poet 不出只有一個詞的整句，照同一套分數直接算
  if (first_end == total)
    return poet_->Evaluate(preceding_text, *first, true);
  WordGraph forced;
  forced[0][first_end - from].push_back(first);
  for (auto it = graph.lower_bound(first_end); it != graph.end(); ++it) {
    auto& row = forced[it->first - from];
    for (const auto& ev : it->second)
      row[ev.first - from] = ev.second;
  }
  if (auto sentence = BestSentence(forced, total - from, preceding_text))
    return sentence->weight();
  return std::nullopt;
}

an<Sentence> ScriptTranslation::BestSentence(const WordGraph& graph,
                                             size_t total_length,
                                             const string& preceding_text) {
  if (max_sentences_ > 1) {
    auto sentences =
        poet_->MakeSentences(graph, total_length, preceding_text,
                             max_sentences_, sentence_cutoff_threshold_);
    return sentences.empty() ? nullptr : sentences.front();
  }
  return poet_->MakeSentence(graph, total_length, preceding_text);
}

// 蓬萊 0078：pos 後面緊接「韻母（介音）＋聲調鍵」、中間沒有聲母時，回傳聲調鍵後面的位置（照打的那個音節的結尾）；
// 不是這種情形回傳 0。pos 前一個鍵是聲調鍵（音節已經打完）、pos 就是聲調鍵（ㄋ|ˇ）都不算
static size_t TonedSyllableEnd(const string& input, size_t pos) {
  if (pos == 0 || pos >= input.length() ||
      PenglaiKeyCorrector::IsToneKey(input[pos - 1]))
    return 0;
  size_t q = pos;
  while (q < input.length() && !PenglaiKeyCorrector::IsInitialKey(input[q]) &&
         !PenglaiKeyCorrector::IsToneKey(input[q]))
    ++q;
  if (q == pos || q >= input.length() ||
      !PenglaiKeyCorrector::IsToneKey(input[q]))
    return 0;
  return q + 1;
}

// 蓬萊 0078：詞沒收「吃到 toned_end」的讀音時看最後一個字：從 p（from ≤ p < end，單字是 from）到 toned_end 照打是
// 一個完整音節（不是修正邊），最後一個字的單字讀音收了它，而且跟 base（吃到 end 的詞條）最後一個音節第一個注音相同
// （同一個字的另一個讀音，不是剛好接得上的別的音節），就回傳最後一個音節換成這個讀音的詞條；找不到回傳空的。
// 不用「p 到 end 有簡拼邊」來定位：整段輸入的音節圖裡，單獨的聲母後面接得成完整音節時，簡拼那條邊不在
static an<DictEntry> CharReadingEntry(Dictionary* dict,
                                      const SyllableGraph& graph,
                                      size_t from,
                                      size_t end,
                                      size_t toned_end,
                                      const DictEntry& base) {
  if (base.code.empty() || base.text.empty())
    return nullptr;
  size_t tail = base.text.length() - 1;
  while (tail > 0 &&
         (static_cast<unsigned char>(base.text[tail]) & 0xC0) == 0x80)
    --tail;
  const string last_char = base.text.substr(tail);
  const bool single = base.code.size() == 1;
  if (single != (tail == 0))
    return nullptr;
  auto first_symbol = [&](SyllableId id) {
    Code code;
    code.push_back(id);
    vector<string> syllables;
    if (!dict->Decode(code, &syllables) || syllables.empty() ||
        syllables[0].empty())
      return string();
    const string& syllable = syllables[0];
    size_t n = 1;
    while (n < syllable.length() &&
           (static_cast<unsigned char>(syllable[n]) & 0xC0) == 0x80)
      ++n;
    return syllable.substr(0, n);
  };
  const string initial = first_symbol(base.code.back());
  if (initial.empty())
    return nullptr;
  for (size_t p = end; p-- > from;) {
    if (single != (p == from))
      continue;
    auto row = graph.edges.find(p);
    if (row == graph.edges.end())
      continue;
    auto full = row->second.find(toned_end);
    if (full == row->second.end())
      continue;
    auto found = dict->Lookup(graph, p);
    if (!found)
      continue;
    auto chars = found->find(toned_end);
    if (chars == found->end())
      continue;
    for (auto& it = chars->second; !it.exhausted();) {
      auto e = it.Peek();
      if (e && e->text == last_char && e->code.size() == 1 &&
          !e->IsPredictiveMatch() && first_symbol(e->code[0]) == initial) {
        auto spelling = full->second.find(e->code[0]);
        if (spelling != full->second.end() &&
            !spelling->second.is_correction &&
            spelling->second.type == kNormalSpelling) {
          auto entry = New<DictEntry>(base);
          entry->code.back() = e->code[0];
          return entry;
        }
      }
      if (!it.Next())
        break;
    }
  }
  return nullptr;
}

an<Phrase> ScriptTranslation::ExtendSelected(Dictionary* dict,
                                             UserDictionary* user_dict,
                                             const an<Phrase>& selected,
                                             const string& preceding_text,
                                             bool* evaluated) {
  *evaluated = false;
  if (!dict || !dict->prism() || selected->start() != start_)
    return nullptr;
  // 最後一個詞：整句是最後一個成分（前面的詞兩種吃法都一樣，當成前文）；詞就是它自己
  auto sentence = As<Sentence>(selected);
  const DictEntry* last = &selected->entry();
  size_t last_start = selected->start();
  string context = preceding_text;
  if (sentence) {
    const auto& components = sentence->components();
    if (components.empty())
      return nullptr;
    last = &components.back();
    last_start = selected->end() - sentence->word_lengths().back();
    for (size_t i = 0; i + 1 < components.size(); ++i)
      context += components[i].text;
  }
  if (last->code.empty() || last->text.empty())
    return nullptr;
  syllabifier_->BuildSyllableGraph(*dict->prism());
  const auto& graph = syllabifier_->syllable_graph();
  const size_t from = last_start - start_;
  const size_t end = selected->end() - start_;
  if (graph.edges.find(from) == graph.edges.end())
    return nullptr;
  // 同一個起點、同樣文字的詞條，每個終點留分數最高的（學習紀錄的也算，記著是哪邊的）
  map<size_t, pair<an<DictEntry>, bool>> same;
  auto keep = [&](const auto& found, bool user) {
    if (!found)
      return;
    for (auto& y : *found) {
      for (auto& it = y.second; !it.exhausted();) {
        auto e = it.Peek();
        if (e && e->text == last->text && !e->IsPredictiveMatch()) {
          auto& slot = same[y.first];
          if (!slot.first || e->weight > slot.first->weight)
            slot = {e, user};
        }
        if (!it.Next())
          break;
      }
    }
  };
  if (user_dict)
    keep(user_dict->Lookup(graph, from), true);
  keep(dict->Lookup(graph, from, &translator_->blacklist()), false);
  // 換成吃到 best_end 的 best（整句只換最後一個成分）
  auto extend_to = [&](const pair<an<DictEntry>, bool>& best, size_t best_end,
                       double score) {
    an<Phrase> result;
    if (sentence) {
      auto extended = New<Sentence>(translator_->language());
      const auto& components = sentence->components();
      const auto& lengths = sentence->word_lengths();
      size_t pos = 0;
      for (size_t i = 0; i + 1 < components.size(); ++i) {
        pos += lengths[i];
        extended->Extend(components[i], pos, components[i].weight);
      }
      extended->Extend(*best.first, best_end, score);
      extended->Offset(start_);
      result = extended;
    } else {
      result = New<Phrase>(translator_->language(),
                           best.second ? "user_phrase" : "phrase", start_,
                           start_ + best_end, best.first);
    }
    result->set_syllabifier(syllabifier_);
    result->set_preedit(syllabifier_->GetPreeditString(*result));
    return result;
  };
  // 蓬萊 0078：選到的詞停在一個照打的完整音節中間（561i␣ 是 ㄓˊ ㄅㄛˉ，選「直播」只吃到 ㄅ，ㄛˉ 落單變成「喔」）。
  // 聲調鍵就是音節結尾：後面緊接「韻母＋聲調鍵」、中間沒有聲母，吃到聲調鍵剛好是這個詞收過的讀音（比重 0% 的也算；
  // 詞沒收、最後一個字收過這個讀音也算），而且引擎自己最通順的讀法在這裡沒有切開，就直接吃到聲調鍵，不比分數：
  // 比重是選字之前猜讀音用的，使用者已經選了這個詞。學習紀錄跟著記這個讀音，下次照打就排得上來。
  // 最通順的讀法在這裡切開的（ㄋ|ㄧˇ|ㄨ 你以為，游標停在 ㄋ 後面換成「妳」）照舊比分數
  if (const size_t toned_end = TonedSyllableEnd(input_, end)) {
    // 只認照打就是完整音節的讀音：同樣文字的詞條是靠修正邊吃到聲調鍵的（ㄚ|ㄞ˙ 選「啊」，按鍵模型把 ㄞ 當多按的鍵
    // 修成 ㄚ˙）不算，照舊比分數
    auto typed_as_syllable = [&](SyllableId id) {
      for (size_t p = from; p < end; ++p) {
        auto row = graph.edges.find(p);
        if (row == graph.edges.end())
          continue;
        auto full = row->second.find(toned_end);
        if (full == row->second.end())
          continue;
        auto spelling = full->second.find(id);
        if (spelling != full->second.end() &&
            !spelling->second.is_correction &&
            spelling->second.type == kNormalSpelling)
          return true;
      }
      return false;
    };
    pair<an<DictEntry>, bool> forced;
    auto found = same.find(toned_end);
    if (found != same.end()) {
      const auto& entry = found->second.first;
      if (!entry->code.empty() && typed_as_syllable(entry->code.back()))
        forced = found->second;
    } else {
      auto base = same.find(end);
      forced = {CharReadingEntry(dict, graph, from, end, toned_end,
                                 base != same.end() ? *base->second.first
                                                    : *last),
                false};
    }
    if (forced.first) {
      WordGraph words = LookupWordGraph(dict, user_dict, nullptr);
      const size_t total = graph.interpreted_length;
      an<Sentence> top = BestSentence(words, total, preceding_text);
      bool cut = false;
      if (top) {
        top->Offset(start_);
        top->set_syllabifier(syllabifier_);
        cut = syllabifier_->Syllabify(top.get()).HasVertex(start_ + end);
      }
      if (!cut) {
        *evaluated = true;
        auto score = ScoreSplit(words, from, forced.first, toned_end, context);
        return extend_to(forced, toned_end,
                         score ? *score : forced.first->weight);
      }
    }
  }
  if (same.upper_bound(end) == same.end())
    return nullptr;
  *evaluated = true;
  WordGraph words = LookupWordGraph(dict, user_dict, nullptr);
  // 現在的吃法：同一份圖查到的詞條（分數跟多吃的同一套算法）；查不到時用選到的那個
  auto base = same.find(end);
  an<DictEntry> base_entry =
      base != same.end() ? base->second.first : New<DictEntry>(*last);
  auto base_score = ScoreSplit(words, from, base_entry, end, context);
  std::optional<double> best_score;
  size_t best_end = 0;
  pair<an<DictEntry>, bool> best;
  for (auto it = same.upper_bound(end); it != same.end(); ++it) {
    auto score = ScoreSplit(words, from, it->second.first, it->first, context);
    if (score && (!best_score || *score > *best_score)) {
      best_score = score;
      best_end = it->first;
      best = it->second;
    }
  }
  if (!PreferSplit(base_score, best_score, translator_->split_penalty()))
    return nullptr;
  return extend_to(best, best_end, *best_score);
}

// 蓬萊：英文單字進整句

namespace {

struct EnglishSpan {
  size_t start;
  size_t end;
  double zipf;
  size_t length() const { return end - start; }
  bool in_lexicon = true;  // false：單字表外的字母串（english_letter_runs）或數字
  bool digits = false;     // 整段數字（digit_runs）
  bool short_word = false; // 比 english_min_length 短、靠後面的空白才收的單字表詞（english_space_min_length）
};

size_t utf8_length(const string& text) {
  size_t k = 0;
  for (unsigned char c : text)
    k += (c & 0xC0) != 0x80;
  return k;
}

// 判斷用的中文讀法：原本的第一候選或前幾個整句
struct Reading {
  string text;
  string lower;                         // 英文字母轉小寫（比對英文詞用）
  vector<pair<size_t, string>> words;   // （蓋住幾個鍵, 文字），沒蓋住整段輸入時是空的
  double score = 0;
};

// 局部比較：把讀法裡英文段那幾個鍵的字換成英文、其他字不動。全是漢字、鍵數等於字數的詞（首符號）
// 一字一鍵，可以從字中間換；其他詞只能整個換。英文段的邊界對不上時回傳 false
bool ReplaceSpans(const Reading& reading,
                  const vector<EnglishSpan>& config,
                  const string& input,
                  string* out) {
  if (reading.words.empty())
    return false;
  struct Unit {
    size_t start, end;
    string text;
  };
  vector<Unit> units;
  size_t pos = 0;
  for (const auto& w : reading.words) {
    bool han = utf8_length(w.second) == w.first;
    for (unsigned char c : w.second)
      han = han && c >= 0x80;
    if (han) {
      for (size_t i = 0, k = 0; i < w.second.size(); ++k) {
        size_t j = i + 1;
        while (j < w.second.size() && (w.second[j] & 0xC0) == 0x80)
          ++j;
        units.push_back({pos + k, pos + k + 1, w.second.substr(i, j - i)});
        i = j;
      }
    } else {
      units.push_back({pos, pos + w.first, w.second});
    }
    pos += w.first;
  }
  auto on_boundary = [&](size_t p) {
    if (p == pos)
      return true;
    for (const auto& u : units)
      if (u.start == p)
        return true;
    return false;
  };
  for (const auto& s : config) {
    if (s.end > pos || !on_boundary(s.start) || !on_boundary(s.end))
      return false;
  }
  out->clear();
  for (const auto& u : units) {
    bool inside = false;
    for (const auto& s : config) {
      if (s.start == u.start)
        *out += input.substr(s.start, s.length());
      inside = inside || (s.start <= u.start && u.end <= s.end);
    }
    if (!inside)
      *out += u.text;
  }
  return true;
}

// 英文候選的切點是組成它的每個詞的邊界（移游標時一次跳一個詞）
class EnglishSyllabifier : public PhraseSyllabifier {
 public:
  explicit EnglishSyllabifier(vector<size_t> vertices)
      : vertices_(std::move(vertices)) {}
  Spans Syllabify(const Phrase* phrase) override {
    Spans spans;
    spans.set_vertices(vector<size_t>(vertices_));
    return spans;
  }

 private:
  vector<size_t> vertices_;
};

// 照字面的候選（英文詞、數字、按鍵原字）：組字區顯示原字，切點只有頭尾
an<Phrase> LiteralPhrase(const Language* language,
                         const string& type,
                         size_t start,
                         size_t end,
                         const an<DictEntry>& entry) {
  entry->preedit = entry->text;
  auto phrase = New<Phrase>(language, type, start, end, entry);
  phrase->set_syllabifier(New<EnglishSyllabifier>(vector<size_t>{start, end}));
  return phrase;
}

inline bool is_lowercase_letter(char c) {
  return c >= 'a' && c <= 'z';
}

inline bool is_digit(char c) {
  return c >= '0' && c <= '9';
}

}  // namespace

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

bool ScriptTranslation::EnrollSegment(
    Dictionary* dict,
    UserDictionary* user_dict,
    size_t seg_start,
    size_t seg_end,
    map<pair<size_t, size_t>, an<WordGraph>>* cache,
    WordGraph* graph) {
  auto key = std::make_pair(seg_start, seg_end);
  auto found = cache->find(key);
  an<WordGraph> part;
  if (found != cache->end()) {
    part = found->second;
  } else {
    // 這一段自己切音節、查詞：整段輸入的切法只要有一條全是正常拼法的路，
    // 就會刪掉簡拼（algo/syllabifier.cc），英文前後的那段可能因此切不出來
    bool is_rear = seg_end == input_.length();
    // 蓬萊：同一段輸入（起點、終點、內容、是不是最後一段）切出來、查到的一樣，沿用上一鍵的（SentenceCache）
    SentenceCache* sc = translator_->sentence_cache(dict, user_dict);
    SentenceCache::SegmentKey skey{
        seg_start, seg_end, input_.substr(seg_start, seg_end - seg_start),
        is_rear};
    if (sc->FindSegment(skey, &part)) {
      (*cache)[key] = part;
    } else {
      Syllabifier syllabifier(translator_->delimiters(),
                              is_rear && translator_->enable_completion(),
                              translator_->strict_spelling());
      if (corrector_)
        syllabifier.EnableCorrection(corrector_);
      syllabifier.SetGlueSpellings(translator_->glue_spellings());
      SyllableGraph syllable_graph;
      string seg = input_.substr(seg_start, seg_end - seg_start);
      size_t consumed =
          syllabifier.BuildSyllableGraph(seg, *dict->prism(), &syllable_graph);
      // 整段都要切得開（英文後面緊接聲調鍵時，後段第一鍵就切不開）
      // 蓬萊：到輸入結尾的那段，音節圖跟主路徑的音節圖從 seg_start 以後逐條邊相同時，每個頂點查到的跟主音節圖
      // 從對應頂點查到的一樣（學習紀錄、詞典的查法和參數、EnrollEntries 收的順序跟 LookupWordGraph 相同），
      // 用 MainRow：主路徑這一鍵查過、沿用過的直接拿，沒查過的查主音節圖、記著（同一鍵幾種英文切法的最後一段、
      // 之後 4D 組整句都共用）。詞條物件共用，跟快照之間共用一樣。簡拼每按一鍵最後一段都換，原本每種切法都重查
      if (consumed == seg.length() && is_rear &&
          same_suffix_graph(syllabifier_->syllable_graph(), syllable_graph,
                            seg_start)) {
        part = New<WordGraph>();
        for (const auto& x : syllable_graph.edges)
          (*part)[seg_start + x.first] =
              *MainRow(dict, user_dict, seg_start + x.first).entries;
      } else if (consumed == seg.length()) {
        part = New<WordGraph>();
        for (const auto& x : syllable_graph.edges) {
          map<int, DictEntryList> by_end_pos;
          if (user_dict) {
            EnrollEntries(by_end_pos, user_dict->Lookup(
                                          syllable_graph, x.first,
                                          translator_->max_user_phrase_syllables()));
          }
          EnrollEntries(by_end_pos, dict->Lookup(syllable_graph, x.first,
                                                 &translator_->blacklist()));
          auto& same_start_pos = (*part)[seg_start + x.first];
          for (auto& y : by_end_pos) {
            same_start_pos[seg_start + y.first] = std::move(y.second);
          }
        }
      }
      (*cache)[key] = part;
      sc->segments[skey] = part;
    }
  }
  if (!part)
    return false;
  for (const auto& x : *part) {
    auto& same_start_pos = (*graph)[x.first];
    for (const auto& y : x.second) {
      auto& entries = same_start_pos[y.first];
      entries.insert(entries.end(), y.second.begin(), y.second.end());
    }
  }
  return true;
}

void ScriptTranslation::MakeEnglishCandidates(Dictionary* dict,
                                              UserDictionary* user_dict) {
  // 蓬萊：英文段沿用上一鍵切好、查好的（EnrollSegment）；這一鍵沒用到的，下一鍵就丟掉
  {
    SentenceCache* sc = translator_->sentence_cache(dict, user_dict);
    sc->last_segments = std::move(sc->segments);
    sc->segments.clear();
  }
  const auto& lexicon = translator_->english_lexicon();
  const auto& judge = translator_->english_judge();
  const size_t n = input_.length();
  const size_t min_length =
      static_cast<size_t>((std::max)(1, translator_->english_min_length()));
  const size_t space_min_length = static_cast<size_t>(
      (std::max)(1, translator_->english_space_min_length()));
  // 1. 連續的小寫字母裡，單字表對得上的每一段；有判斷表又開了 english_letter_runs 時，
  //    整串字母（頭尾各少 0–english_letter_trim 個）也算一段，通不通交給判斷
  vector<EnglishSpan> spans;
  for (size_t i = 0; i < n;) {
    if (!is_lowercase_letter(input_[i])) {
      ++i;
      continue;
    }
    size_t run_end = i;
    while (run_end < n && is_lowercase_letter(input_[run_end]))
      ++run_end;
    // 後面緊接空白時，整串字母剛好是一個單字表詞的可以短到 english_space_min_length（AI 空白）；
    // 長串裡的一小段不算（auto 空白的 to、xbox 空白的 box 會把對的長詞拆開）
    const bool space_after = translator_->english_space() && run_end < n &&
                             input_[run_end] == ' ';
    const size_t first_min =
        space_after ? (std::min)(min_length, space_min_length) : min_length;
    for (size_t a = i; a < run_end; ++a) {
      for (size_t b = a + first_min;
           b <= run_end && b - a <= lexicon->max_length(); ++b) {
        if (b - a < min_length && (a != i || b != run_end))
          continue;
        double zipf = 0.0;
        if (lexicon->Find(input_.substr(a, b - a), &zipf)) {
          spans.push_back({a, b, zipf});
          spans.back().short_word = b - a < min_length;
        }
      }
    }
    if (judge && translator_->english_letter_runs()) {
      const size_t trim = static_cast<size_t>(
          (std::max)(0, translator_->english_letter_trim()));
      for (size_t a = i; a <= i + trim && a < run_end; ++a) {
        for (size_t b = run_end; b + trim >= run_end && b > a; --b) {
          if (b - a < min_length)
            break;
          bool known = false;
          for (const auto& s : spans)
            known = known || (s.start == a && s.end == b);
          // 單字表外的字母串：權重只影響英文句之間的先後，判斷時不看
          if (!known)
            spans.push_back({a, b, translator_->english_min_zipf(), false});
        }
      }
    }
    // 字母串後面緊接空白：結尾在這裡的英文段把空白也算進去（只剩一個空白的那段本來就組不成）
    if (translator_->english_space() && run_end < n && input_[run_end] == ' ') {
      for (auto& s : spans) {
        if (s.end == run_end)
          s.end = run_end + 1;
      }
    }
    i = run_end;
  }
  // 1b. 整段都是數字鍵（大千的 0–9 是注音：1ㄅ 2ㄉ 3ˇ 4ˋ 5ㄓ 6ˊ 7˙ 8ㄚ 9ㄞ 0ㄢ）：數字也算一段，通不通交給判斷
  bool digits = judge && translator_->digit_runs() && start_ == 0 &&
                n >= static_cast<size_t>(
                         (std::max)(1, translator_->digit_min_length()));
  for (size_t i = 0; digits && i < n; ++i)
    digits = is_digit(input_[i]);
  // 1c. 按鍵層語言辨識（translator/english_keylid）：有一串連續字母至少 english_keylid_min_length 個才算
  const auto& keylid = translator_->english_keylid();
  bool use_keylid = false;
  if (judge && keylid) {
    const size_t lmin = static_cast<size_t>(
        (std::max)(1, translator_->keylid_params().min_length));
    for (size_t i = 0, run = 0; i < n && !use_keylid; ++i) {
      run = is_lowercase_letter(input_[i]) ? run + 1 : 0;
      use_keylid = run >= lmin;
    }
  }
  if (spans.empty() && !digits && !use_keylid)
    return;
  // 收了連著的聲調鍵（speller/digit_tones）：中文切不開整段，只有數字讀得完，直接排第一
  const bool digit_tones = digits && translator_->HasDigitTonePair(input_);

  // 2. 切法：每一段自己一種；最長的 6 段裡互不重疊的兩段一種（一句最多兩段英文，
  //    跟離線模擬 tools/lm/ntc.py 相同）
  vector<vector<EnglishSpan>> configs;
  for (const auto& s : spans)
    configs.push_back({s});
  vector<EnglishSpan> longest(spans);
  std::stable_sort(longest.begin(), longest.end(),
                   [](const EnglishSpan& x, const EnglishSpan& y) {
                     return x.length() > y.length();
                   });
  if (longest.size() > 6)
    longest.resize(6);
  std::sort(longest.begin(), longest.end(),
            [](const EnglishSpan& x, const EnglishSpan& y) {
              return x.start < y.start || (x.start == y.start && x.end < y.end);
            });
  for (size_t p = 0; p < longest.size(); ++p) {
    for (size_t q = p + 1; q < longest.size(); ++q) {
      if (longest[p].end <= longest[q].start)
        configs.push_back({longest[p], longest[q]});
    }
  }
  if (digits) {
    EnglishSpan whole{0, n, 0.0};
    whole.in_lexicon = false;
    whole.digits = true;
    configs.push_back({whole});
  }

  auto make_entry = [this](const EnglishSpan& s) {
    auto entry = New<DictEntry>();
    entry->text = input_.substr(s.start, s.length());
    translator_->EnglishCode(entry->text, &entry->code);
    // 單字的 log 機率（Zipf 是每十億詞的次數取 log10）
    entry->weight =
        (s.zipf - 9.0) * std::log(10.0) + translator_->english_weight();
    return entry;
  };
  const string separator =
      translator_->FormatPreedit(translator_->delimiters().substr(0, 1));

  // 3. 每種切法組一句：中文段各自切音節、查詞，跟英文邊放進同一張詞圖，
  //    由 Poet 跟語言模型一起排，英文前後的中文吃得到彼此當前文
  struct Made {
    an<Phrase> cand;
    const vector<EnglishSpan>* config;
    double score;  // 判斷分數 − τ × 英文段數（沒有判斷表時是整句權重）
    double margin = 0;  // 跟最通順的中文讀法比（局部比較）多出來的分數，> 0 才能排第一
  };
  const string preceding_text = translator_->GetPrecedingText(start_);
  map<pair<size_t, size_t>, an<WordGraph>> cache;
  // 一種切法組一句（中文段組不出來時回傳 nullptr）
  auto compose = [&](const vector<EnglishSpan>& config) -> an<Sentence> {
    WordGraph graph;
    size_t pos = 0;
    for (const auto& s : config) {
      if (s.start > pos &&
          !EnrollSegment(dict, user_dict, pos, s.start, &cache, &graph))
        return nullptr;
      graph[s.start][s.end].push_back(make_entry(s));
      pos = s.end;
    }
    if (pos < n && !EnrollSegment(dict, user_dict, pos, n, &cache, &graph))
      return nullptr;
    auto sentence = poet_->MakeSentence(graph, n, preceding_text);
    if (!sentence || sentence->empty())
      return nullptr;
    // 組字區：中文段照 preedit_format 顯示注音，英文照字面，詞跟詞之間放分隔符號
    string preedit;
    vector<size_t> vertices{start_};
    size_t p = 0;
    for (size_t k = 0; k < sentence->size(); ++k) {
      size_t len = sentence->word_lengths()[k];
      bool english = false;
      for (const auto& s : config)
        english = english || (s.start == p && s.end == p + len);
      // 帶著空白的英文（english_space）：那個空白就是分隔
      if (k > 0 && !(translator_->english_space() && preedit.back() == ' '))
        preedit += separator;
      preedit += english ? input_.substr(p, len)
                         : translator_->FormatPreedit(input_.substr(p, len));
      p += len;
      vertices.push_back(start_ + p);
    }
    sentence->Offset(start_);
    sentence->set_preedit(preedit);
    sentence->set_syllabifier(New<EnglishSyllabifier>(std::move(vertices)));
    return sentence;
  };
  vector<Made> made;
  an<Phrase> word;
  for (const auto& config : configs) {
    const auto& last = config.back();
    if (config.size() == 1 && last.start == 0) {
      if (last.end == n) {
        // 整段就是英文詞（Poet 不收只有一個詞的整句）：當成一個完整的英文候選
        auto entry = make_entry(last);
        made.push_back({LiteralPhrase(translator_->language(),
                                      last.digits ? "digits" : "english",
                                      start_, start_ + n, entry),
                        &config, entry->weight});
        continue;
      }
      // 開頭就是英文詞：另給那個詞（不是整句，不參加判斷，排在英文句後面）。
      // 單字表外的字母串、數字不另給（它們排在 english_letter_position，開頭那段不該擠到第二）
      if (last.in_lexicon && !last.short_word &&
          (!word || last.length() > word->end() - start_)) {
        word = LiteralPhrase(translator_->language(), "english", start_,
                             start_ + last.end, make_entry(last));
      }
    }
    auto sentence = compose(config);
    if (!sentence)
      continue;
    made.push_back({sentence, &config, sentence->weight()});
  }

  // 4. 判斷：英文候選照「判斷分數 − τ × 英文段數 − english_letter_penalty × 單字表外的段數」排
  //    （數字段的分數是每位 log(1/10)，另外扣 digit_penalty）。英文候選裡的英文詞，原本的第一候選都已經有
  //    （不分大小寫）的不要（只是把後面的中文重組得更短）。排第一的條件（10/29 改）：
  //    - 中文那邊取原本的第一候選和前 english_judge_readings 個整句裡判斷分數最高的讀法；已經把同一段讀成
  //      同一個英文詞的讀法不算（它不是另一種中文讀法）。
  //    - 局部比較：把那個讀法裡英文段那幾個鍵的字換成英文、其他字不動，比換之前高才排第一。英文前後的中文
  //      怎麼重組不算進判斷（顯示的還是 Poet 重組的那句）；切點對不上詞的邊界時用重組的那句比。
  //    - 第一候選裡有學過 english_judge_learned 字以上的詞就不換。
  //    - 單字表外的字母串、數字（退回按鍵原本的字）：整段剛好是一個詞（不是組出來的句子）時不當候選，
  //      輪到下一個英文候選判斷。數字只看夠常用的詞（whole_common_word），冷僻詞照常判斷。
  //    - 沒意義的英文不出（0080，Jason 11/13：upjouccjowji52l「因為也會回頭我知道」第 6–9 個是 upjouccjow我知道、
  //      有pjouccjow我知道、up為以後會痛我知道、因為uc回頭我知道）：
  //      a. 單字表外的字母串：按鍵層語言辨識（english_keylid）把這幾個鍵當一段英文，跟最佳切法差 english_letter_margin
  //         以上（字母不像英文、當注音鍵順得多）的不當候選，不佔名額、輪到下一個判斷。沒有按鍵層的表時不擋。
  //      b. 沒排第一的字母串、按鍵層候選：整句權重比最通順的中文整句（原本的第一候選；它是一個詞時用第一個整句）低
  //         「english_sentence_margin × 英文段數」以上的不出。英文詞的權重是固定的，差這麼多是換掉的那幾個鍵原本是
  //         通順的中文、換成英文之後前後的字也接不起來。排第一的不看這條（那是判斷表決定的）。
  std::unique_ptr<EnglishKeylid::Lattice> lattice;
  if (use_keylid)
    lattice = keylid->Analyze(input_, translator_->keylid_params());
  const double letter_margin = translator_->english_letter_margin();
  auto unlike_english = [&](const vector<EnglishSpan>& config) {
    if (!lattice || letter_margin < 0)
      return false;
    for (const auto& s : config) {
      if (s.in_lexicon || s.digits)
        continue;
      // english_space 把後面緊接的空白算進這段：問按鍵層時只問字母
      const size_t end = input_[s.end - 1] == ' ' ? s.end - 1 : s.end;
      if (lattice->Gap(s.start, end) < -letter_margin)
        return true;
    }
    return false;
  };
  an<Phrase> base;  // 最通順的中文整句
  const double sentence_margin = translator_->english_sentence_margin();
  auto too_weak = [&](const an<Phrase>& cand, size_t segments) {
    return base && sentence_margin >= 0 &&
           cand->weight() <
               base->weight() - sentence_margin * static_cast<double>(
                                                      (std::max<size_t>)(1, segments));
  };
  bool promote = false;
  bool whole_word = false;
  // 蓋住整段的那個詞學過（commit_count > 0）或夠常用（比重 ≥ kDigitWordMinWeight）才擋數字：
  // 冷僻詞、學習紀錄裡 0 次的詞不算「按鍵剛好拼出一個詞」的證據。
  // 09（ㄢㄞ）只拼得出 essay 才有的「暗藹」（171 次）、萌典的「菴藹」（169 次），Jason 要的是 09（11/10）。
  // −14 約是 essay 335 次；空學習紀錄兩鍵數字整段是一個詞的 26 組裡只有 09 低於它（次低是 85 阿朱 −13.3）
  bool whole_common_word = false;
  constexpr double kDigitWordMinWeight = -14.0;
  vector<Reading> readings;
  // 這幾段英文，原本的第一候選都已經有（不分大小寫）
  auto all_in_first = [&](const vector<EnglishSpan>& config) {
    return !readings.empty() &&
           std::all_of(config.begin(), config.end(), [&](const EnglishSpan& s) {
             return readings[0].lower.find(input_.substr(
                        s.start, s.length())) != string::npos;
           });
  };
  if (judge) {
    CheckEmpty();  // 建構時是 exhausted，Evaluate 最後才更新；這時 english_ 還是空的
    auto first = PeekFirstCandidate();
    auto add_reading = [&](const an<Phrase>& p) {
      Reading r;
      r.text = p->text();
      for (const auto& x : readings)
        if (x.text == r.text)
          return;
      r.lower = r.text;
      for (char& c : r.lower) {
        if (c >= 'A' && c <= 'Z')
          c = c - 'A' + 'a';
      }
      size_t covered = 0;
      if (auto sentence = As<Sentence>(p)) {
        for (size_t k = 0; k < sentence->size(); ++k) {
          r.words.push_back(
              {sentence->word_lengths()[k], sentence->components()[k].text});
          covered += sentence->word_lengths()[k];
        }
      } else {
        r.words.push_back({p->end() - p->start(), r.text});
        covered = p->end() - p->start();
      }
      if (p->start() != start_ || covered != n)
        r.words.clear();
      r.score = judge->Score(r.text);
      readings.push_back(std::move(r));
    };
    int learned = 0;
    if (first && Is<Sentence>(first) && first->start() == start_ &&
        first->end() == start_ + n) {
      base = first;
    } else if (!sentences_.empty() && sentences_.front()->start() == start_ &&
               sentences_.front()->end() == start_ + n) {
      base = sentences_.front();
    }
    if (first) {
      add_reading(first);
      if (auto sentence = As<Sentence>(first)) {
        for (const auto& e : sentence->components()) {
          if (e.commit_count > 0)
            learned = (std::max)(learned, static_cast<int>(utf8_length(e.text)));
        }
      } else {
        if (first->entry().commit_count > 0)
          learned = static_cast<int>(utf8_length(first->text()));
        whole_word = first->end() == start_ + n;
        whole_common_word =
            whole_word && (first->entry().commit_count > 0 ||
                           first->entry().weight >= kDigitWordMinWeight);
      }
    }
    const size_t k_readings = static_cast<size_t>(
        (std::max)(0, translator_->english_judge_readings()));
    for (size_t k = 0; k < sentences_.size() && k < k_readings; ++k)
      add_reading(sentences_[k]);
    const double tau = translator_->english_judge_tau();
    vector<Made> kept;
    for (auto& m : made) {
      if (all_in_first(*m.config))
        continue;
      const bool is_digits = m.config->front().digits;
      // 數字：每位 log(1/10)（判斷表的分數不看數字）
      const double raw = is_digits ? -std::log(10.0) * static_cast<double>(n)
                                   : judge->Score(m.cand->text());
      double penalty = tau * static_cast<double>(m.config->size());
      for (const auto& s : *m.config) {
        if (s.digits)
          penalty += translator_->digit_penalty();
        else if (!s.in_lexicon)
          penalty += translator_->english_letter_penalty();
      }
      m.score = raw - penalty;
      // 最通順的中文讀法：第一個（原本的第一候選）一定算，其他的已經有這幾個英文詞就不算
      const Reading* best = nullptr;
      for (size_t k = 0; k < readings.size(); ++k) {
        bool same = k > 0;
        for (const auto& s : *m.config) {
          same = same && readings[k].lower.find(input_.substr(
                             s.start, s.length())) != string::npos;
        }
        if (!same && (!best || readings[k].score > best->score))
          best = &readings[k];
      }
      double local = raw;
      string replaced;
      if (best && !is_digits &&
          ReplaceSpans(*best, *m.config, input_, &replaced))
        local = judge->Score(replaced);
      m.margin = best ? local - penalty - best->score
                      : std::numeric_limits<double>::infinity();
      if (is_digits && digit_tones)
        m.margin = std::numeric_limits<double>::infinity();
      kept.push_back(m);
    }
    made.swap(kept);
    // 開頭的英文詞也一樣：原本的第一候選已經有就不另給
    if (word && !readings.empty() &&
        readings[0].lower.find(word->text()) != string::npos)
      word.reset();
    const int guard = translator_->english_judge_learned();
    promote = !(guard > 0 && learned >= guard) || digit_tones;
  }

  // 5. 照分數排（沒有判斷表時是整句權重），跟原本的整句、彼此重複的拿掉，
  //    最多 english_max_sentences 個；開頭的英文詞排在這幾個後面
  // 同分（同一句文字，切法不同）時英文鍵數多的優先：組字區顯示成英文
  auto english_keys = [](const Made& m) {
    size_t k = 0;
    for (const auto& s : *m.config)
      k += s.length();
    return k;
  };
  std::stable_sort(made.begin(), made.end(),
                   [&](const Made& x, const Made& y) {
                     return x.score > y.score ||
                            (x.score == y.score &&
                             english_keys(x) > english_keys(y));
                   });
  set<string> seen;
  for (const auto& sentence : sentences_)
    seen.insert(sentence->text());
  bool decided = false;
  for (const auto& m : made) {
    if (static_cast<int>(english_.size() + english_late_.size()) >=
        translator_->english_max_sentences())
      break;
    // 單字表外的字母串、數字：沒排第一時排在 english_letter_position。第一候選是蓋住整段的一個詞時
    // 不當候選（不佔 english_max_sentences 的名額），輪到下一個英文候選判斷
    bool fallback = false;
    bool late = false;  // 沒排第一時排在 english_letter_position（短的單字表詞也是：不擠掉第二名的中文）
    for (const auto& s : *m.config) {
      fallback = fallback || !s.in_lexicon;
      late = late || !s.in_lexicon || s.short_word;
    }
    if (fallback && whole_word &&
        (!m.config->front().digits || whole_common_word))
      continue;
    // 字母不像英文的字母串也不當候選（不佔名額，輪到下一個）
    if (fallback && unlike_english(*m.config))
      continue;
    if (seen.count(m.cand->text()))
      continue;
    // 排第一：排在最前面的那個英文候選，比最通順的中文讀法高
    bool first_here = false;
    if (judge && !decided) {
      decided = true;
      first_here = promote && m.margin > 0;
      english_first_ = first_here;
    }
    // 沒排第一的字母串：整句比最通順的中文整句差太多的不出（數字、單字表的詞照舊）
    if (!first_here && fallback && !m.config->front().digits &&
        too_weak(m.cand, m.config->size()))
      continue;
    seen.insert(m.cand->text());
    if (late && !first_here)
      english_late_.push_back(m.cand);
    else
      english_.push_back(m.cand);
  }
  if (word && seen.insert(word->text()).second)
    english_.push_back(word);

  // 6. 按鍵層語言辨識：同一串按鍵比中文注音鍵模型和英文字母模型（兩狀態分段 Viterbi），強制某一段是英文的最佳切法
  //    跟最佳切法差 english_keylid_margin 以內的，照差距取前 english_keylid_candidates 段（單字表、字母串已經有的
  //    切法不算，輪到下一段）。每段照「強制這段是英文」的那條切法組一句：切法裡其他的英文段也照字面（單字表的詞用
  //    單字表的權重）。原本的第一候選已經有這幾個英文的、跟前面的候選同一句的不要；整句比最通順的中文整句差太多的
  //    也不要（english_sentence_margin，見 4.）。不判斷、不排第一：
  //    另外放在 keylid_，ScriptTranslator::Query 排在第 english_keylid_position 個起
  if (!use_keylid)
    return;
  set<pair<size_t, size_t>> known;
  for (const auto& s : spans)
    known.insert({s.start, s.end});
  set<vector<pair<size_t, size_t>>> tried;
  const size_t max_keylid = static_cast<size_t>(
      (std::max)(0, translator_->english_keylid_max()));
  int left = translator_->english_keylid_candidates();
  for (const auto& span : lattice->spans()) {
    if (left <= 0 || keylid_.size() >= max_keylid)
      break;
    // 1. 的英文段把後面緊接的空白算進去了（english_space），比對時也照算
    const bool spaced = translator_->english_space() && span.end < n &&
                        input_[span.end] == ' ';
    if (known.count({span.start, span.end + (spaced ? 1 : 0)}))
      continue;
    --left;
    auto path = lattice->Path(span);
    if (!tried.insert(path).second)
      continue;
    vector<EnglishSpan> config;
    for (const auto& seg : path) {
      double zipf = 0;
      if (seg.second - seg.first >= min_length &&
          lexicon->Find(input_.substr(seg.first, seg.second - seg.first),
                        &zipf))
        config.push_back({seg.first, seg.second, zipf});
      else
        config.push_back(
            {seg.first, seg.second, translator_->english_min_zipf(), false});
      // 英文段後面緊接空白（english_space）：跟 1. 一樣把空白算進這段，不然那個空白單獨成一段中文、
      // 整句組不出來（modifier key：modifier 後面的空白）
      auto& s = config.back();
      if (translator_->english_space() && s.end < n && input_[s.end] == ' ')
        s.end = s.end + 1;
    }
    if (all_in_first(config))
      continue;
    an<Phrase> cand;
    if (config.size() == 1 && config[0].start == 0 && config[0].end == n) {
      // 整段都是英文：跟單字表外的字母串一樣，第一候選是蓋住整段的一個詞時不另給
      if (whole_word)
        continue;
      cand = LiteralPhrase(translator_->language(), "keylid", start_,
                           start_ + n, make_entry(config[0]));
    } else {
      cand = compose(config);
      if (!cand)
        continue;
      cand->set_type("keylid");
    }
    if (too_weak(cand, config.size()))
      continue;
    if (seen.insert(cand->text()).second)
      keylid_.push_back(cand);
  }
}

}  // namespace rime
