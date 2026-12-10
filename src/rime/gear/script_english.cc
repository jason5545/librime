//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 蓬萊：從 script_translator.cc 拆出來：英文單字進整句、按鍵層語言辨識
//
#include <rime/gear/script_translator_internal.h>

namespace rime {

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

}  // namespace

namespace script_detail {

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

}  // namespace script_detail

namespace {

inline bool is_lowercase_letter(char c) {
  return c >= 'a' && c <= 'z';
}

inline bool is_digit(char c) {
  return c >= '0' && c <= '9';
}

}  // namespace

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
