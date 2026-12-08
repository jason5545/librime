//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-11-20 GONG Chen <chen.sst@gmail.com>
//
#include <algorithm>
#include <boost/range/adaptor/reversed.hpp>
#include <rime/common.h>
#include <rime/composition.h>
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/key_event.h>
#include <rime/key_table.h>
#include <rime/menu.h>
#include <rime/schema.h>
#include <rime/gear/navigator.h>
#include <rime/gear/translator_commons.h>

namespace rime {

static Navigator::ActionDef navigation_actions[] = {
    {"rewind", &Navigator::Rewind},
    {"forward", &Navigator::Forward},
    {"left_by_char", &Navigator::LeftByChar},
    {"right_by_char", &Navigator::RightByChar},
    {"left_by_syllable", &Navigator::LeftBySyllable},
    {"right_by_syllable", &Navigator::RightBySyllable},
    {"left_by_char_no_loop", &Navigator::LeftByCharNoLoop},
    {"right_by_char_no_loop", &Navigator::RightByCharNoLoop},
    {"left_by_syllable_no_loop", &Navigator::LeftBySyllableNoLoop},
    {"right_by_syllable_no_loop", &Navigator::RightBySyllableNoLoop},
    {"home", &Navigator::Home},
    {"end", &Navigator::End},
    Navigator::kActionNoop};

Navigator::Navigator(const Ticket& ticket)
    : Processor(ticket), KeyBindingProcessor(navigation_actions) {
  // default key bindings: Left/Right move the caret in horizontal text,
  // Up/Down in vertical text; the keypad twins move by character.
  auto bind = [this](int orientation, int backward, int forward) {
    const int keypad = XK_KP_Home - XK_Home;
    auto& keymap = get_keymap(orientation);
    keymap.Bind({backward, 0}, &Navigator::Rewind);
    keymap.Bind({backward, kControlMask}, &Navigator::LeftBySyllable);
    keymap.Bind({backward + keypad, 0}, &Navigator::LeftByChar);
    keymap.Bind({forward, 0}, &Navigator::Forward);
    keymap.Bind({forward, kControlMask}, &Navigator::RightBySyllable);
    keymap.Bind({forward + keypad, 0}, &Navigator::RightByChar);
    keymap.Bind({XK_Home, 0}, &Navigator::Home);
    keymap.Bind({XK_KP_Home, 0}, &Navigator::Home);
    keymap.Bind({XK_End, 0}, &Navigator::End);
    keymap.Bind({XK_KP_End, 0}, &Navigator::End);
  };
  bind(Horizontal, XK_Left, XK_Right);
  bind(Vertical, XK_Up, XK_Down);

  Config* config = engine_->schema()->config();
  LoadConfig(config, "navigator", Horizontal);
  LoadConfig(config, "navigator/vertical", Vertical);
  config->GetString("speller/delimiter", &delimiters_);
  string syllable_jump_position;
  if (config->GetString("navigator/syllable_jump_position",
                        &syllable_jump_position)) {
    if (syllable_jump_position == "before_delimiter") {
      syllable_jump_position_ = BeforeDelimiter;
    } else {
      syllable_jump_position_ = AfterDelimiter;
    }
  }

  select_connection_ = engine_->context()->select_notifier().connect(
      [this](Context* ctx) { OnSelect(ctx); });
  // 蓬萊：切點給前端（手機的展開候選面板列「分段」），見 PublishStops
  formatter_.Load(config->GetList("translator/preedit_format"));
  update_connection_ = engine_->context()->update_notifier().connect(
      [this](Context* ctx) {
        PublishStops(ctx);
        PublishReadings(ctx);
      });
}

Navigator::~Navigator() {
  select_connection_.disconnect();
  update_connection_.disconnect();
}

ProcessResult Navigator::ProcessKeyEvent(const KeyEvent& key_event) {
  if (key_event.release())
    return kNoop;
  Context* ctx = engine_->context();
  if (!ctx->IsComposing())
    return kNoop;
  TextOrientation text_orientation =
      ctx->get_option("_vertical") ? Vertical : Horizontal;
  return KeyBindingProcessor::ProcessKeyEvent(key_event, ctx, text_orientation,
                                              FallbackOptions::All);
}

void Navigator::OnSelect(Context* ctx) {
  spans_.Clear();
}

bool Navigator::LeftBySyllable(Context* ctx) {
  BeginMove(ctx);
  size_t confirmed_pos = ctx->composition().GetConfirmedPosition();
  JumpLeft(ctx, confirmed_pos, true);
  return true;
}

bool Navigator::LeftBySyllableNoLoop(Context* ctx) {
  BeginMove(ctx);
  size_t confirmed_pos = ctx->composition().GetConfirmedPosition();
  JumpLeft(ctx, confirmed_pos, false);
  return true;
}

bool Navigator::LeftByChar(Context* ctx) {
  BeginMove(ctx);
  MoveLeft(ctx) || GoToEnd(ctx);
  return true;
}

bool Navigator::LeftByCharNoLoop(Context* ctx) {
  BeginMove(ctx);
  MoveLeft(ctx);
  return true;
}

bool Navigator::Rewind(Context* ctx) {
  BeginMove(ctx);
  size_t confirmed_pos = ctx->composition().GetConfirmedPosition();
  // take a jump leftwards when there are multiple non-confirmed spans,
  // but not from the middle of a span.
  if (spans_.Count(confirmed_pos, spans_.end()) > 1 &&
      spans_.HasVertex(ctx->caret_pos())) {
    JumpLeft(ctx, confirmed_pos, true);
  } else {
    MoveLeft(ctx);
  }
  return true;
}

bool Navigator::Forward(Context* ctx) {
  BeginMove(ctx);
  size_t confirmed_pos = ctx->composition().GetConfirmedPosition();
  // when half-selected, count the rest spans.
  if (spans_.Count(confirmed_pos, spans_.end()) > 1 &&
      spans_.HasVertex(ctx->caret_pos())) {
    JumpRight(ctx, confirmed_pos, true);
  } else {
    MoveRight(ctx);
  }
  return true;
}

bool Navigator::RightBySyllable(Context* ctx) {
  BeginMove(ctx);
  size_t confirmed_pos = ctx->composition().GetConfirmedPosition();
  JumpRight(ctx, confirmed_pos, true);
  return true;
}

bool Navigator::RightBySyllableNoLoop(Context* ctx) {
  BeginMove(ctx);
  JumpRight(ctx, 0, false);
  return true;
}

bool Navigator::RightByChar(Context* ctx) {
  BeginMove(ctx);
  MoveRight(ctx) || GoHome(ctx);
  return true;
}

bool Navigator::RightByCharNoLoop(Context* ctx) {
  BeginMove(ctx);
  MoveRight(ctx);
  return true;
}

bool Navigator::Home(Context* ctx) {
  BeginMove(ctx);
  GoHome(ctx);
  return true;
}

bool Navigator::End(Context* ctx) {
  BeginMove(ctx);
  GoToEnd(ctx);
  return true;
}

void Navigator::BeginMove(Context* ctx) {
  ctx->BeginEditing();
  // update spans
  if (input_ != ctx->input() || ctx->caret_pos() > spans_.end()) {
    input_ = ctx->input();
    spans_.Clear();
    CollectSpans(ctx, &spans_);
  }
}

// 每一段的切點：反白的候選的音節切點，加上段落的頭尾（蓬萊 0063、0070、0081 借切點）
void Navigator::CollectSpans(Context* ctx, Spans* spans) {
  for (const auto& seg : ctx->composition()) {
    auto selected =
        As<Phrase>(Candidate::GetGenuineCandidate(seg.GetSelectedCandidate()));
    size_t covered = seg.start;
    if (selected) {
      spans->AddSpans(selected->spans());
      covered = selected->end();
      spans->AddVertex(covered);
    }
    // 蓬萊：反白的候選只蓋住前段時（翻頁、↑↓ 移到短的詞），後段沒有切點，← 會一下跳到那個詞後面、
    // 中間的音節全跳過。後段借反白之前的候選的切點（0063）。
    // 只借在反白結尾也有切點的候選（0070）：不然會借到另一條切法（dangan 反白「但」dan，
    // 第一個「檔案」是 dang|an，借來就多一個 dang 後面的切點；往下找到「單幹」dan|gan 才借）。
    // 只看反白之前的候選，都已經算好了，不會多翻譯；一個都沒有就跟上游一樣，後段不加切點
    if (covered < seg.end && seg.menu) {
      bool borrowed = false;
      for (size_t i = 0; i < seg.selected_index; ++i) {
        auto cand = As<Phrase>(
            Candidate::GetGenuineCandidate(seg.menu->GetCandidateAt(i)));
        if (!cand || cand == selected || cand->start() > covered ||
            cand->end() <= covered)
          continue;
        Spans rest = cand->spans();
        if (!rest.HasVertex(covered))
          continue;
        for (size_t pos = covered;;) {
          size_t next = rest.NextStop(pos);
          if (next == pos || next > seg.end)
            break;
          spans->AddVertex(next);
          pos = next;
        }
        borrowed = true;
        break;
      }
      // 0081：沒有候選可借（「的為…」切在 ㄉ|ㄨㄟ，反白「等我」蓋到 ㄉ ㄨ），照音節圖把後段
      // 照打的音節切出來，不然 ← 一下跳過整段。先問反白的候選，再問前面的（同一張音節圖）
      for (size_t i = 0; !borrowed && i <= seg.selected_index; ++i) {
        auto cand = i == seg.selected_index
                        ? selected
                        : As<Phrase>(Candidate::GetGenuineCandidate(
                              seg.menu->GetCandidateAt(i)));
        if (!cand || !cand->syllabifier())
          continue;
        Spans rest = cand->syllabifier()->SyllabifyRange(covered, seg.end);
        if (rest.Count() == 0)
          continue;
        spans->AddSpans(rest);
        borrowed = true;
      }
    }
    spans->AddSpan(seg.start, seg.end);
  }
}

// 蓬萊（0099）：把 ← 會停的切點寫進 property penglai_stops，手機的展開候選面板照它列「分段」，
// 點一下把游標設過去（librime 只翻譯游標前面的輸入），不用一直按 ←。
// 格式：第一行是已確認的位置，之後由前到後每行「切點\t上一個切點到這裡的讀音」（照 translator/preedit_format），
// 到翻譯的結尾。只有一段（← 本來就逐鍵走）時是空的。
// 游標在結尾才重算；游標移開結尾時選單只翻到游標，切點留著原本的，輸入變了才清掉。
// 跟 BeginMove 用同一套規則（CollectSpans），另算一份、不碰 spans_，← → 的行為不變
void Navigator::PublishStops(Context* ctx) {
  static const string kProperty = "penglai_stops";
  const string& input = ctx->input();
  string value;
  if (ctx->IsComposing() && !input.empty()) {
    if (ctx->caret_pos() < input.length()) {
      if (input == published_input_)
        return;
    } else {
      Spans spans;
      CollectSpans(ctx, &spans);
      size_t confirmed = ctx->composition().GetConfirmedPosition();
      size_t end = spans.end();
      if (spans.Count(confirmed, end) > 1) {
        value = std::to_string(confirmed);
        for (size_t pos = confirmed;;) {
          size_t next = spans.NextStop(pos);
          if (next == pos || next > end)
            break;
          string piece = input.substr(pos, next - pos);
          formatter_.Apply(&piece);
          value += "\n" + std::to_string(next) + "\t" + piece;
          pos = next;
        }
      }
    }
  }
  published_input_ = value.empty() ? string() : input;
  if (ctx->get_property(kProperty) != value)
    ctx->set_property(kProperty, value);
}

// 蓬萊（0101）：讀音候選。手機的展開候選面板左欄照 Gboard 列「下一個還沒定下來的音節有哪些讀法」，點一個
// 前端就把輸入的那一段換成完整的拼法。前端設了 property penglai_reading_candidates=1 才算（貂毫不設，
// 電腦上整條路不走），寫進 property penglai_readings：第一行「起點\t終點\t整段輸入」，之後每行
// 「讀音\t完整拼法（按鍵）」；沒有對象是空字串。照畫面上排最前面的整句翻譯器候選算（過濾器重排之後的順序）
void Navigator::PublishReadings(Context* ctx) {
  static const string kFlag = "penglai_reading_candidates";
  static const string kProperty = "penglai_readings";
  static const string kLocks = "penglai_reading_locks";
  // 鎖住的讀音只管這一次組字：送出、清掉之後就不留（ScriptSyllabifier::ApplyReadingLocks 讀它）
  if (!ctx->IsComposing() && !ctx->get_property(kLocks).empty())
    ctx->set_property(kLocks, string());
  if (ctx->get_property(kFlag) != "1")
    return;
  string value;
  const string& input = ctx->input();
  if (ctx->IsComposing() && !input.empty() && !ctx->composition().empty()) {
    const Segment& seg = ctx->composition().back();
    if (seg.status < Segment::kSelected && seg.menu) {
      // 前面幾個可能是別的翻譯器的候選（自訂詞、英文），往後找到第一個整句翻譯器的
      for (size_t i = 0; i < 5; ++i) {
        auto cand = seg.GetCandidateAt(i);
        if (!cand)
          break;
        auto phrase = As<Phrase>(Candidate::GetGenuineCandidate(cand));
        if (phrase && phrase->syllabifier() && !phrase->code().empty()) {
          value = phrase->syllabifier()->Readings(*phrase, input);
          break;
        }
      }
    }
  }
  if (ctx->get_property(kProperty) != value)
    ctx->set_property(kProperty, value);
}

bool Navigator::JumpLeft(Context* ctx, size_t start_pos, bool loop) {
  size_t caret_pos = ctx->caret_pos();
  size_t end_of_translation = spans_.end();
  size_t end_of_input = ctx->input().length();
  size_t span_start_pos = ToSpanStart(caret_pos);
  size_t new_pos =
      // 跳過未翻譯的輸入碼
      (span_start_pos > end_of_translation) ? end_of_translation
      // 迴轉？
      : (loop && span_start_pos <= start_pos)
          ?
          // 若未翻譯完則須重譯，光標迴轉到結尾
          (end_of_input > end_of_translation)
              ? end_of_input
              // 迴轉後向前找
              : (std::max)(start_pos, spans_.PreviousStop(end_of_input))
          // 跳至前一個切分點
          : (std::max)(start_pos, spans_.PreviousStop(span_start_pos));
  if (syllable_jump_position_ == BeforeDelimiter)
    new_pos = ToSyllableEnd(new_pos);
  if (new_pos != caret_pos) {
    ctx->set_caret_pos(new_pos);
    return true;
  }
  return false;
}

bool Navigator::JumpRight(Context* ctx, size_t start_pos, bool loop) {
  size_t caret_pos = ctx->caret_pos();
  size_t end_of_translation = spans_.end();
  size_t end_of_input = ctx->input().length();
  size_t span_end_pos = ToSpanEnd(caret_pos);
  size_t new_pos =
      // 已在結尾則從頭開始向後找
      (loop && span_end_pos == end_of_input) ? spans_.NextStop(start_pos)
      // 跳過未翻譯的輸入碼
      : (span_end_pos >= end_of_translation) ? end_of_input
                                             // 跳至後一個切分點
                                             : spans_.NextStop(span_end_pos);
  if (syllable_jump_position_ == BeforeDelimiter)
    new_pos = ToSyllableEnd(new_pos);
  if (new_pos != caret_pos) {
    ctx->set_caret_pos(new_pos);
    return true;
  }
  return false;
}

bool Navigator::MoveLeft(Context* ctx) {
  size_t caret_pos = ctx->caret_pos();
  if (caret_pos == 0)
    return false;
  ctx->set_caret_pos(caret_pos - 1);
  return true;
}

bool Navigator::MoveRight(Context* ctx) {
  size_t caret_pos = ctx->caret_pos();
  if (caret_pos >= ctx->input().length())
    return false;
  ctx->set_caret_pos(caret_pos + 1);
  return true;
}

bool Navigator::GoHome(Context* ctx) {
  size_t caret_pos = ctx->caret_pos();
  const Composition& comp = ctx->composition();
  if (!comp.empty()) {
    size_t confirmed_pos = caret_pos;
    for (const Segment& seg : boost::adaptors::reverse(comp)) {
      if (seg.status >= Segment::kSelected) {
        break;
      }
      confirmed_pos = seg.start;
    }
    if (confirmed_pos < caret_pos) {
      ctx->set_caret_pos(confirmed_pos);
      return true;
    }
  }
  if (caret_pos != 0) {
    ctx->set_caret_pos(0);
    return true;
  }
  return false;
}

bool Navigator::GoToEnd(Context* ctx) {
  size_t end_pos = ctx->input().length();
  if (ctx->caret_pos() != end_pos) {
    ctx->set_caret_pos(end_pos);
    return true;
  }
  return false;
}

// Considering delimiters (both leading and trailing), the span can consist of
// four positions:
//
// [ '       '                    syll             '                 '        ']
//   ^        ^                                    ^                           ^
//   | start  |leading_delim_end                   |trailing_delim_start
//   |trailing_delim_end=end
//
// Spans only consider start and end. To jump precisely, sometimes we
// need to fix the current position to a semantic boundary.
//
// Find 'start' if pos in leading delimiters, i.e. [start, leading_delim_end].
size_t Navigator::ToSpanStart(size_t pos) {
  return SkipDelimiterBackward(pos);
}

// Find 'trailing_delim_end' or 'end' if pos in trailing delimiters,
// i.e. [trailing_delim_start, end].
size_t Navigator::ToSpanEnd(size_t pos) {
  return SkipDelimiterForward(pos);
}

// Find 'trailing_delim_start', or the end pos of the actual syllable,
// if pos in trailing delimiters, i.e. [trailing_delim_end, end].
size_t Navigator::ToSyllableEnd(size_t pos) {
  return SkipDelimiterBackward(pos);
}

// Move pos backward (decreasing pos), skipping any delimiter.
size_t Navigator::SkipDelimiterBackward(size_t pos) {
  while (pos > 0 && delimiters_.find(input_[pos - 1]) != string::npos)
    pos--;
  return pos;
}

// Move pos forward (increasing pos), skipping any delimiter.
size_t Navigator::SkipDelimiterForward(size_t pos) {
  while (pos < input_.length() - 1 &&
         delimiters_.find(input_[pos]) != string::npos)
    pos++;
  return pos;
}

}  // namespace rime
