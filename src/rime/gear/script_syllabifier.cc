//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 蓬萊：從 script_translator.cc 拆出來：ScriptSyllabifier（音節圖、切點、讀音）
//
#include <boost/range/adaptor/reversed.hpp>
#include <rime/context.h>
#include <rime/gear/script_translator_internal.h>

namespace rime {

namespace script_detail {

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

}  // namespace script_detail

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

}  // namespace rime
