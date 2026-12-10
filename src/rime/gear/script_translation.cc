//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 蓬萊：從 script_translator.cc 拆出來：ScriptTranslation（出候選、排序）
//
#include <rime/gear/script_translator_internal.h>

namespace rime {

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

}  // namespace rime
