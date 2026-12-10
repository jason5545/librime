//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 蓬萊：從 script_translator.cc 拆出來：整句（查詞圖、跨按鍵沿用、Poet 造句、拆法比較）
//
#include <rime/gear/script_translator_internal.h>

namespace rime {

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

}  // namespace

namespace script_detail {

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

}  // namespace script_detail

namespace {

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

}  // namespace rime
