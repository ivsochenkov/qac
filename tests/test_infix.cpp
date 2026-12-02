// Tests of the positional inverted index (matches inside queries), the one-letter-off lookups,
// the hot lists of first words and of the average-frequency ranking, and the engine features
// that are built on them (tail_below, merge=score, matched_from, completion, the counters).
//
// The index tests compare with a model of the global pool kept by the test itself, after long
// random sequences of writes.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <random>
#include <set>
#include <thread>

#include "qac/engine.hpp"
#include "test_util.hpp"

using namespace qac;
using namespace qac::test;

namespace {

// ---------------------------------------------------------------- model

struct ModelQuery {
  std::vector<std::string> words;
  std::uint32_t freq = 0;
};
using Model = std::map<QueryId, ModelQuery>;

struct Found {
  QueryId id = 0;
  std::uint32_t from = 0;
};

// Live global queries that have `phrase` (and, if given, a word starting with `partial` right
// behind it) somewhere after their first word; best first.
std::vector<Found> oracle_infix(const Model& m, const std::vector<std::string>& phrase,
                                const std::string& partial, std::size_t n) {
  struct C {
    std::uint32_t freq;
    QueryId id;
    std::uint32_t from;
  };
  std::vector<C> c;
  for (const auto& [id, q] : m) {
    if (q.freq == 0) continue;
    for (std::size_t start = 1; start + phrase.size() <= q.words.size(); ++start) {
      if (!std::equal(phrase.begin(), phrase.end(), q.words.begin() + static_cast<std::ptrdiff_t>(start))) continue;
      if (!partial.empty()) {
        if (start + phrase.size() >= q.words.size()) continue;
        if (q.words[start + phrase.size()].compare(0, partial.size(), partial) != 0) continue;
      }
      c.push_back({q.freq, id, static_cast<std::uint32_t>(start)});
      break;  // the first place where it matches
    }
  }
  std::sort(c.begin(), c.end(), [](const C& a, const C& b) {
    return a.freq != b.freq ? a.freq > b.freq : a.id < b.id;
  });
  std::vector<Found> out;
  for (std::size_t i = 0; i < c.size() && i < n; ++i) out.push_back({c[i].id, c[i].from});
  return out;
}

// Every string over {a, b, c} of 1..3 letters: words collide a lot, so phrases occur often.
const std::vector<std::string>& vocabulary() {
  static const std::vector<std::string> w = [] {
    std::vector<std::string> out;
    for (char x : std::string("abc")) {
      out.push_back(std::string(1, x));
      for (char y : std::string("abc")) {
        out.push_back(std::string{x, y});
        for (char z : std::string("abc")) out.push_back(std::string{x, y, z});
      }
    }
    return out;
  }();
  return w;
}

// Random writes, applied to one or two indexes alike, with a model of what they hold.
class Driver {
 public:
  explicit Driver(unsigned seed, bool twin = false) : rng_(seed), has_twin_(twin) {}

  Index idx;
  Index twin;  // the same writes, never given any derived data (the reference for the lists)
  Model model;

  void step() {
    const unsigned r = rng_() % 100;
    if (r < 50) {
      add_global();
    } else if (r < 62) {
      add_user(true);
    } else if (r < 70) {
      add_user(false);
    } else if (r < 82) {
      bump();
    } else if (r < 92) {
      remove_random();
    } else {
      remove_best_of_a_first_word();
    }
  }

  std::string random_query() {
    const auto& words = vocabulary();
    const std::size_t len = 1 + rng_() % 5;
    std::string text;
    for (std::size_t i = 0; i < len; ++i) {
      if (i) text += ' ';
      text += words[rng_() % words.size()];
    }
    return text;
  }

  std::mt19937& rng() { return rng_; }

 private:
  void add_global() { write(random_query(), 1 + rng_() % 6, true, false); }
  void add_user(bool also_global) { write(random_query(), 1 + rng_() % 4, also_global, true); }

  void bump() {
    const auto live = live_ids();
    if (live.empty()) return;
    const ModelQuery& q = model[live[rng_() % live.size()]];
    std::string text;
    for (std::size_t i = 0; i < q.words.size(); ++i) text += (i ? " " : "") + q.words[i];
    write(text, 1 + rng_() % 3, true, false);
  }

  void write(const std::string& text, std::uint32_t count, bool also_global, bool as_user) {
    Index::AddOutcome out;
    if (as_user) {
      const std::uint32_t user = rng_() % 3;
      out = qac::test::add_user(idx, user, text, count, 1, also_global);
      if (has_twin_) qac::test::add_user(twin, user, text, count, 1, also_global);
    } else {
      out = add(idx, text, count);
      if (has_twin_) add(twin, text, count);
    }
    auto& e = model[out.id];
    e.words = split(text);
    if (also_global) e.freq += count;
  }

  void remove_random() {
    const auto live = live_ids();
    if (live.empty()) return;
    remove(live[rng_() % live.size()]);
  }

  // The query most likely to be on a hot list: the best of a first word.
  void remove_best_of_a_first_word() {
    const std::string& w = vocabulary()[rng_() % vocabulary().size()];
    QueryId best = 0;
    for (const auto& [id, q] : model)
      if (q.freq != 0 && q.words[0] == w && (best == 0 || q.freq > model[best].freq)) best = id;
    if (best != 0) remove(best);
  }

  void remove(QueryId id) {
    ASSERT_TRUE(idx.remove_global(id));
    if (has_twin_) ASSERT_TRUE(twin.remove_global(id));
    model[id].freq = 0;
  }

  std::vector<QueryId> live_ids() const {
    std::vector<QueryId> out;
    for (const auto& [id, q] : model)
      if (q.freq != 0) out.push_back(id);
    return out;
  }

  std::mt19937 rng_;
  bool has_twin_;
};

}  // namespace

// ================================================================== inverted index

TEST(InfixIndex, RandomWritesKeepItExact) {
  for (unsigned seed = 1; seed <= 4; ++seed) {
    Driver d(seed);
    std::mt19937 pick(seed * 7);
    unsigned lookups = 0, with_hits = 0;
    const auto check = [&](const std::string& when) {
      const auto& words = vocabulary();
      for (int round = 0; round < 400; ++round) {
        std::vector<std::string> phrase{words[pick() % words.size()]};
        if (pick() % 3 == 0) phrase.push_back(words[pick() % words.size()]);
        static const char* partials[] = {"", "a", "b", "ab", "ca", "bcc"};
        const std::string partial = partials[pick() % 6];
        const std::size_t n = std::vector<std::size_t>{1, 3, 10, 50}[pick() % 4];
        std::vector<WordId> ids;
        if (!resolve(d.idx, phrase, ids)) {
          ASSERT_TRUE(oracle_infix(d.model, phrase, partial, n).empty()) << when;
          continue;
        }
        Index::ScanStats st;
        const auto got = d.idx.top_infix(ids, partial, n, Index::ScanLimits{}, st);
        const auto want = oracle_infix(d.model, phrase, partial, n);
        ASSERT_EQ(got.size(), want.size()) << when << " seed " << seed << " phrase '" << phrase[0] << "' partial '" << partial << "'";
        for (std::size_t i = 0; i < got.size(); ++i) {
          ASSERT_EQ(got[i].id, want[i].id) << when << " rank " << i;
          ASSERT_EQ(got[i].from, want[i].from) << when << " rank " << i;
          ASSERT_EQ(got[i].freq, d.model[got[i].id].freq) << when;
        }
        ASSERT_FALSE(st.truncated) << when;
        ++lookups;
        with_hits += !got.empty();
      }
    };
    for (int i = 0; i < 150; ++i) d.step();  // data first, then the index is switched on
    d.idx.enable_infix_index(true);
    ASSERT_TRUE(d.idx.infix_enabled());
    check("after enabling");
    for (int round = 0; round < 10; ++round) {
      for (int i = 0; i < 50; ++i) d.step();
      check("round " + std::to_string(round));
      if (::testing::Test::HasFatalFailure()) return;
    }
    d.idx.enable_infix_index(true);  // rebuilt from scratch
    check("rebuilt");
    EXPECT_GT(lookups, 1000u);
    EXPECT_GT(with_hits, 200u) << "the test must actually find things";
    EXPECT_GT(d.idx.stats().infix_postings, 0u);
    EXPECT_GT(d.idx.stats().infix_bytes, 0u);
  }
}

TEST(InfixIndex, ACompactedCopyAnswersTheSame) {
  Driver d(11);
  for (int i = 0; i < 400; ++i) d.step();
  d.idx.enable_infix_index(true);
  Index compact = d.idx.compacted();
  EXPECT_FALSE(compact.infix_enabled());  // derived data is not carried over
  compact.enable_infix_index(true);
  for (const auto& w : vocabulary()) {
    std::vector<WordId> a, b;
    const bool known_a = resolve(d.idx, {w}, a);
    const bool known_b = resolve(compact, {w}, b);  // a word only dead queries used is gone
    for (const char* partial : {"", "a", "ab"}) {
      Index::ScanStats s1, s2;
      const auto x = known_a ? d.idx.top_infix(a, partial, 1000, Index::ScanLimits{}, s1) : std::vector<Index::Hit>{};
      const auto y = known_b ? compact.top_infix(b, partial, 1000, Index::ScanLimits{}, s2) : std::vector<Index::Hit>{};
      ASSERT_EQ(x.size(), y.size()) << w << " " << partial;
      for (std::size_t i = 0; i < x.size(); ++i) {
        EXPECT_EQ(x[i].id, y[i].id);  // compaction keeps query ids
        EXPECT_EQ(x[i].from, y[i].from);
      }
    }
  }
}

TEST(InfixIndex, OffMeansNothingIsFoundAndNothingIsHeld) {
  Index idx;
  add(idx, "the quick foxes jump", 3);
  std::vector<WordId> ids;
  ASSERT_TRUE(resolve(idx, {"foxes"}, ids));
  Index::ScanStats st;
  EXPECT_TRUE(idx.top_infix(ids, "ju", 5, Index::ScanLimits{}, st).empty());  // never enabled
  idx.enable_infix_index(true);
  EXPECT_EQ(idx.top_infix(ids, "ju", 5, Index::ScanLimits{}, st).size(), 1u);
  EXPECT_EQ(idx.stats().infix_postings, 4u);  // one for each word of the query
  idx.enable_infix_index(false);
  EXPECT_FALSE(idx.infix_enabled());
  EXPECT_TRUE(idx.top_infix(ids, "ju", 5, Index::ScanLimits{}, st).empty());
  EXPECT_EQ(idx.stats().infix_postings, 0u);
  EXPECT_EQ(idx.stats().infix_bytes, 0u);
}

TEST(InfixIndex, OnlyWhatIsInsideAQueryAndOnlyLiveGlobalQueries) {
  Index idx;
  idx.enable_infix_index(true);  // switched on first: the writes below keep it current
  add(idx, "foxes jump", 5);                 // at the start: the start-of-query lookups find it
  const auto inside = add(idx, "red foxes jump", 4);
  add_user(idx, 1, "blue foxes jump", 3, 1, false);  // only in a user's history: not in the pool
  const auto gone = add(idx, "old foxes jump", 2);
  ASSERT_TRUE(idx.remove_global(gone.id));

  std::vector<WordId> ids;
  ASSERT_TRUE(resolve(idx, {"foxes"}, ids));
  Index::ScanStats st;
  const auto hits = idx.top_infix(ids, "ju", 10, Index::ScanLimits{}, st);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, inside.id);
  EXPECT_EQ(hits[0].from, 1u);

  // the user's query joins the pool when it is added to it
  add_user(idx, 1, "blue foxes jump", 3, 1, true);
  EXPECT_EQ(idx.top_infix(ids, "ju", 10, Index::ScanLimits{}, st).size(), 2u);
  // a query that came back after being removed is found again
  add(idx, "old foxes jump", 7);
  const auto again = idx.top_infix(ids, "ju", 10, Index::ScanLimits{}, st);
  ASSERT_EQ(again.size(), 3u);
  EXPECT_EQ(text_of(idx, again[0].id), "old foxes jump");
}

TEST(InfixIndex, ThePhraseHasToBeConsecutiveAndInOrder) {
  Index idx;
  idx.enable_infix_index(true);
  add(idx, "x quick brown fox", 1);
  add(idx, "x brown quick fox", 1);
  add(idx, "x quick red brown fox", 1);
  std::vector<WordId> ids;
  ASSERT_TRUE(resolve(idx, {"quick", "brown"}, ids));
  Index::ScanStats st;
  const auto hits = idx.top_infix(ids, "f", 10, Index::ScanLimits{}, st);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(text_of(idx, hits[0].id), "x quick brown fox");
  EXPECT_EQ(idx.top_infix(ids, "", 10, Index::ScanLimits{}, st).size(), 1u);  // nothing typed after the phrase
  // the word after the phrase must exist: "fox" is the last word of its query
  ASSERT_TRUE(resolve(idx, {"brown", "fox"}, ids));
  EXPECT_TRUE(idx.top_infix(ids, "f", 10, Index::ScanLimits{}, st).empty());
}

TEST(InfixIndex, TheBudgetBoundsTheScanAndSaysSo) {
  Index idx;
  idx.enable_infix_index(true);
  for (int i = 0; i < 300; ++i) add(idx, "head zz tail" + std::to_string(i), 1 + i % 7);
  std::vector<WordId> ids;
  ASSERT_TRUE(resolve(idx, {"zz"}, ids));

  Index::ScanStats whole;
  EXPECT_EQ(idx.top_infix(ids, "tail", 10, Index::ScanLimits{}, whole).size(), 10u);
  EXPECT_FALSE(whole.truncated);
  EXPECT_EQ(whole.scanned, 300u);  // the posting list of the rarest word

  Index::ScanLimits small;
  small.max_visited = 50;
  Index::ScanStats cut;
  EXPECT_LE(idx.top_infix(ids, "tail", 10, small, cut).size(), 10u);
  EXPECT_TRUE(cut.truncated);
  EXPECT_EQ(cut.scanned, 50u);
}

TEST(InfixIndex, TheRarestWordOfThePhraseDrivesTheScan) {
  Index idx;
  idx.enable_infix_index(true);
  for (int i = 0; i < 500; ++i) add(idx, "x common filler" + std::to_string(i), 1);  // "common" occurs 500 times
  add(idx, "y common rare thing", 9);
  std::vector<WordId> ids;
  ASSERT_TRUE(resolve(idx, {"common", "rare"}, ids));
  Index::ScanStats st;
  const auto hits = idx.top_infix(ids, "th", 5, Index::ScanLimits{}, st);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(st.scanned, 1u) << "only the posting list of 'rare' may be read";
}

TEST(InfixIndex, AverageRankSeesTheSameQueries) {
  Driver d(3);
  for (int i = 0; i < 300; ++i) d.step();
  d.idx.enable_infix_index(true);
  std::vector<WordId> ids;
  ASSERT_TRUE(resolve(d.idx, {"a"}, ids));
  Index::ScanStats s1, s2;
  const auto by_freq = d.idx.top_infix(ids, "", 1000, Index::ScanLimits{}, s1);
  const auto by_avg = d.idx.top_infix(ids, "", 1000, Index::ScanLimits{}, s2, Index::GlobalRank::AverageWordFrequency);
  ASSERT_EQ(by_freq.size(), by_avg.size());
  std::set<QueryId> a, b;
  for (const auto& h : by_freq) a.insert(h.id);
  for (const auto& h : by_avg) b.insert(h.id);
  EXPECT_EQ(a, b);
  for (std::size_t i = 1; i < by_avg.size(); ++i)  // ordered by the mean word frequency
    EXPECT_GE(static_cast<unsigned __int128>(by_avg[i - 1].word_sum) * by_avg[i].words,
              static_cast<unsigned __int128>(by_avg[i].word_sum) * by_avg[i - 1].words);
}

// ================================================================== fuzzy candidates

TEST(FuzzyCandidates, AreTheWordsStartingWithAFormOneLetterAway) {
  // words of the bytes 1..3 (the letter codes the lookup tries), all 81 of four letters
  std::vector<std::string> dict;
  for (char a = 1; a <= 3; ++a)
    for (char b = 1; b <= 3; ++b)
      for (char c = 1; c <= 3; ++c)
        for (char e = 1; e <= 3; ++e) dict.push_back(std::string{a, b, c, e});
  Index idx;
  for (std::size_t i = 0; i < dict.size(); ++i) {
    std::vector<std::string_view> w{dict[i]};
    idx.add_global(w, 1);
  }
  const unsigned letters = 3;
  for (const std::string & partial : {std::string{1, 2, 3, 1}, std::string{3, 3, 2, 2}, std::string{2, 1, 1, 3}}) {
    // the oracle: every form of `partial` with one letter deleted, swapped, replaced or added
    std::set<std::string> variants;
    for (std::size_t i = 0; i < partial.size(); ++i) {
      variants.insert(partial.substr(0, i) + partial.substr(i + 1));
      for (char c = 1; c <= 3; ++c) {
        std::string v = partial;
        v[i] = c;
        variants.insert(v);
      }
    }
    for (std::size_t i = 0; i + 1 < partial.size(); ++i) {
      std::string v = partial;
      std::swap(v[i], v[i + 1]);
      variants.insert(v);
    }
    for (std::size_t i = 0; i <= partial.size(); ++i)
      for (char c = 1; c <= 3; ++c) variants.insert(partial.substr(0, i) + std::string(1, c) + partial.substr(i));
    variants.erase(partial);
    std::set<std::string> want;
    for (const auto& word : dict)
      for (const auto& v : variants)
        if (word.compare(0, v.size(), v) == 0) want.insert(word);

    Index::ScanLimits lim;
    lim.max_candidates = 1000;
    Index::ScanStats st;
    std::set<std::string> got;
    for (WordId id : idx.fuzzy_candidates(partial, letters, lim, st)) got.insert(std::string(idx.word(id)));
    EXPECT_EQ(got, want);
    EXPECT_FALSE(st.truncated);
  }
}

TEST(FuzzyCandidates, NeedThreeLettersAndRespectTheLimits) {
  Index idx;
  std::vector<std::string_view> w{"foxes"};
  idx.add_global(w, 1);
  Index::ScanStats st;
  EXPECT_TRUE(idx.fuzzy_candidates(std::string{'f', 'o'}, 3, Index::ScanLimits{}, st).empty());
  EXPECT_TRUE(idx.fuzzy_candidates("fox", 0, Index::ScanLimits{}, st).empty());
  Index::ScanLimits tiny;
  tiny.max_typo_probes = 3;
  Index::ScanStats cut;
  idx.fuzzy_candidates("foxs", 30, tiny, cut);
  EXPECT_TRUE(cut.truncated);
  EXPECT_LE(cut.visited, 3u);
}

// ================================================================== hot heads, average-rank lists

TEST(HotHeads, ListsOfFirstWordsAreExactUnderWrites) {
  for (unsigned seed = 1; seed <= 3; ++seed) {
    Driver d(seed, true);
    for (int i = 0; i < 200; ++i) d.step();
    d.idx.enable_hot_prefixes({2, 3, 5});  // five heads, three served
    unsigned heads_served = 0, scans = 0;
    const auto check = [&](const std::string& when) {
      for (const auto& w : vocabulary()) {
        std::vector<WordId> ids;
        if (!resolve(d.idx, {w}, ids)) continue;
        for (std::size_t n : {1u, 2u, 3u}) {
          Index::ScanStats st;
          const auto got = d.idx.top_global(ids, "", n, Index::ScanLimits{}, st);
          // the model: the best queries whose first word is w
          std::vector<std::pair<std::uint32_t, QueryId>> want;
          for (const auto& [id, q] : d.model)
            if (q.freq != 0 && q.words[0] == w) want.emplace_back(q.freq, id);
          std::sort(want.begin(), want.end(), [](const auto& a, const auto& b) {
            return a.first != b.first ? a.first > b.first : a.second < b.second;
          });
          ASSERT_EQ(got.size(), std::min(n, want.size())) << when << " " << w << " n=" << n;
          for (std::size_t i = 0; i < got.size(); ++i) ASSERT_EQ(got[i].id, want[i].second) << when << " " << w;
          (st.hot ? heads_served : scans) += 1;
        }
      }
    };
    check("after enabling");
    for (int round = 0; round < 8; ++round) {
      for (int i = 0; i < 40; ++i) d.step();
      check("round " + std::to_string(round));
      if (::testing::Test::HasFatalFailure()) return;
    }
    EXPECT_GT(heads_served, 0u) << "some of the first words must have been answered from a list";
    EXPECT_GT(scans, 0u) << "the other first words are scanned";
  }
}

TEST(HotHeads, OnlyTheChosenWordsAndOnlyAsACompleteWord) {
  Index idx;
  for (const char* q : {"weather today", "weather tomorrow", "weather", "weekend plans", "wedding", "wedding dress"})
    add(idx, q, 4);
  add(idx, "weather today", 10);
  idx.enable_hot_prefixes({2, 10, 1});  // one head: "weather" (the most queries)
  std::vector<WordId> ids;
  ASSERT_TRUE(resolve(idx, {"weather"}, ids));
  Index::ScanStats st;
  auto hits = idx.top_global(ids, "", 10, Index::ScanLimits{}, st);
  EXPECT_TRUE(st.hot);
  ASSERT_EQ(hits.size(), 3u);
  EXPECT_EQ(text_of(idx, hits[0].id), "weather today");

  ASSERT_TRUE(resolve(idx, {"wedding"}, ids));
  Index::ScanStats other;
  EXPECT_EQ(idx.top_global(ids, "", 10, Index::ScanLimits{}, other).size(), 2u);
  EXPECT_FALSE(other.hot) << "not a chosen head word";

  ASSERT_TRUE(resolve(idx, {"weather"}, ids));
  Index::ScanStats typed;
  idx.top_global(ids, "to", 10, Index::ScanLimits{}, typed);  // a word is being typed after it
  EXPECT_FALSE(typed.hot);
}

TEST(HotLists, AverageRankIsAnsweredFromThemAndIsExactWhenTheListIsWhole) {
  for (unsigned seed = 1; seed <= 3; ++seed) {
    Driver d(seed, true);
    for (int i = 0; i < 250; ++i) d.step();
    d.idx.enable_hot_prefixes({2, 100, 0});  // lists large enough to hold every set of this data
    unsigned served = 0;
    for (const auto& w : vocabulary()) {
      if (w.size() > 2) continue;
      for (std::size_t n : {1u, 5u, 20u}) {
        Index::ScanStats a, b;
        const auto hot = d.idx.top_global({}, w, n, Index::ScanLimits{}, a, Index::GlobalRank::AverageWordFrequency);
        const auto scan = d.twin.top_global({}, w, n, Index::ScanLimits{}, b, Index::GlobalRank::AverageWordFrequency);
        if (!a.hot) continue;
        ++served;
        EXPECT_FALSE(b.hot);
        if (a.truncated) continue;  // approximate: the best of the most frequent ones
        ASSERT_EQ(hot.size(), scan.size()) << w << " n=" << n;
        for (std::size_t i = 0; i < hot.size(); ++i) EXPECT_EQ(hot[i].id, scan[i].id) << w << " rank " << i;
      }
    }
    EXPECT_GT(served, 20u);
  }
}

// ================================================================== engine

namespace {

EngineConfig make_config(const TempDir& dir, SnapshotMode mode = SnapshotMode::Inline,
                         const std::string& sub = "data") {
  EngineConfig c;
  c.data_dir = dir.sub(sub);
  c.fsync = FsyncPolicy::Never;
  c.snapshot_mode = mode;
  c.snapshot_interval_s = 0;
  c.snapshot_wal_bytes = 0;
  c.cache_entries = 0;
  return c;
}

const Alphabet& alphabet() {
  static const Alphabet a = Alphabet::load(std::string(QAC_DATA_DIR) + "/alphabet.txt");
  return a;
}

CompleteRequest request(const std::string& q, std::size_t n = 10) {
  CompleteRequest r;
  r.query = q;
  r.n = n;
  r.m = 0;
  return r;
}

std::vector<std::string> texts(const std::vector<Suggestion>& v) {
  std::vector<std::string> out;
  for (const auto& s : v) out.push_back(s.text);
  return out;
}

using Strings = std::vector<std::string>;

void fill_foxes(Engine& e) {
  ASSERT_TRUE(e.add_global("the quick foxes jump", 3).ok());
  ASSERT_TRUE(e.add_global("foxes juggernaut", 2).ok());
  ASSERT_TRUE(e.add_global("red foxes jump high", 5).ok());
}

}  // namespace

TEST(InfixEngine, FindsQueriesThatContainTheTypedWords) {
  TempDir dir;
  Engine e(alphabet(), make_config(dir));
  fill_foxes(e);

  auto r = e.complete(request("foxes ju"));
  ASSERT_TRUE(r.ok()) << r.message;
  // the query that starts with the words first, then the ones that have them inside (best first)
  EXPECT_EQ(texts(r.global), (Strings{"foxes juggernaut", "red foxes jump high", "the quick foxes jump"}));
  EXPECT_FALSE(r.global[0].infix);
  EXPECT_TRUE(r.global[0].completion.empty());
  EXPECT_TRUE(r.global[1].infix);
  EXPECT_EQ(r.global[1].completion, "foxes jump high");  // the query from where the match starts
  EXPECT_EQ(r.global[2].completion, "foxes jump");
  for (const auto& s : r.global) {
    EXPECT_EQ(s.matched_words, 2u);
    EXPECT_EQ(s.matched_from, 0u);  // the whole input was matched
  }

  auto off = request("foxes ju");
  off.infix = false;
  EXPECT_EQ(texts(e.complete(off).global), (Strings{"foxes juggernaut"}));

  // with a complete word and nothing after it
  r = e.complete(request("foxes "));
  EXPECT_EQ(texts(r.global), (Strings{"foxes juggernaut", "red foxes jump high", "the quick foxes jump"}));
}

TEST(InfixEngine, ReportsWhereInTheInputAMatchStartsSoThatItCanBeApplied) {
  TempDir dir;
  Engine e(alphabet(), make_config(dir));
  fill_foxes(e);

  const std::string typed = "Long ago the quick foxes ju";
  const auto r = e.complete(request(typed));
  ASSERT_TRUE(r.ok());
  // "the quick foxes jump" contains "quick foxes ju": the tail of three words
  ASSERT_FALSE(r.global.empty());
  const auto it = std::find_if(r.global.begin(), r.global.end(), [](const Suggestion& s) { return s.text == "the quick foxes jump"; });
  ASSERT_NE(it, r.global.end());
  EXPECT_TRUE(it->infix);
  EXPECT_EQ(it->matched_words, 3u);
  EXPECT_EQ(it->matched_from, 13u);  // "quick" starts at the 13th character
  // applying it: what comes before matched_from stays, the rest is replaced by the completion
  EXPECT_EQ(typed.substr(0, it->matched_from) + it->completion, "Long ago the quick foxes jump");

  // a match at the start of the query is applied with its text
  const auto start = std::find_if(r.global.begin(), r.global.end(), [](const Suggestion& s) { return s.text == "foxes juggernaut"; });
  ASSERT_NE(start, r.global.end());
  EXPECT_EQ(start->matched_from, 19u);  // "foxes"
  EXPECT_EQ(typed.substr(0, start->matched_from) + start->text, "Long ago the quick foxes juggernaut");
}

TEST(InfixEngine, SwitchedOffInTheConfigNothingIsHeldAndNothingFound) {
  TempDir dir;
  EngineConfig cfg = make_config(dir);
  cfg.infix = false;
  Engine e(alphabet(), cfg);
  fill_foxes(e);
  EXPECT_EQ(texts(e.complete(request("foxes ju")).global), (Strings{"foxes juggernaut"}));
  EXPECT_EQ(e.stats().index.infix_postings, 0u);
}

TEST(InfixEngine, KeepsUpWithWritesAndSurvivesRestartAndOptimize) {
  TempDir dir;
  EngineConfig cfg = make_config(dir);
  auto e = std::make_unique<Engine>(alphabet(), cfg);
  fill_foxes(*e);
  const auto infix_texts = [&](const std::string& typed) {
    auto req = request(typed, 20);
    req.tail = 0;
    req.typo = false;
    Strings out;
    for (const auto& s : e->complete(req).global)
      if (s.infix) out.push_back(s.text);
    return out;
  };
  EXPECT_EQ(infix_texts("foxes ju"), (Strings{"red foxes jump high", "the quick foxes jump"}));

  ASSERT_TRUE(e->add_global("a big foxes jumper", 9).ok());  // a write after the index was built
  EXPECT_EQ(infix_texts("foxes ju"), (Strings{"a big foxes jumper", "red foxes jump high", "the quick foxes jump"}));
  const auto gone = e->add_global("red foxes jump high", 1);  // the same query again: counted, not duplicated
  EXPECT_EQ(infix_texts("foxes ju").size(), 3u);
  ASSERT_TRUE(e->remove_global(gone.id).ok());
  EXPECT_EQ(infix_texts("foxes ju"), (Strings{"a big foxes jumper", "the quick foxes jump"}));

  ASSERT_TRUE(e->snapshot().ok());
  ASSERT_TRUE(e->add_global("one more foxes jump", 1).ok());  // only in the log
  e.reset();
  e = std::make_unique<Engine>(alphabet(), cfg);  // restart: snapshot + log, the index built again
  EXPECT_EQ(infix_texts("foxes ju"), (Strings{"a big foxes jumper", "the quick foxes jump", "one more foxes jump"}));
  ASSERT_TRUE(e->optimize().ok());
  EXPECT_EQ(infix_texts("foxes ju"), (Strings{"a big foxes jumper", "the quick foxes jump", "one more foxes jump"}));
  ASSERT_TRUE(e->add_global("after optimize foxes jump", 2).ok());
  EXPECT_EQ(infix_texts("foxes ju").size(), 4u);
  EXPECT_GT(e->stats().index.infix_postings, 0u);
}

// ================================================================== the fallbacks

TEST(TailBelow, StopsTheFallbacksOnceEnoughWasFound) {
  TempDir dir;
  Engine e(alphabet(), make_config(dir));
  ASSERT_TRUE(e.add_global("big red foxes jump high", 1).ok());
  ASSERT_TRUE(e.add_global("red foxes jump", 10).ok());

  auto r = request("big red foxes ju");  // tail_below defaults to n: shorter tails fill the list
  r.typo = false;
  EXPECT_EQ(texts(e.complete(r).global), (Strings{"big red foxes jump high", "red foxes jump"}));
  r.tail_below = 1;  // fallbacks only if nothing was found
  EXPECT_EQ(texts(e.complete(r).global), (Strings{"big red foxes jump high"}));
  r.tail_below = 0;  // treated as 1
  EXPECT_EQ(texts(e.complete(r).global), (Strings{"big red foxes jump high"}));
  r.tail_below = 2;
  EXPECT_EQ(texts(e.complete(r).global).size(), 2u);

  // nothing found by the first lookup: the fallback runs, whatever the threshold
  auto none = request("zzz red foxes ju");
  none.typo = false;
  none.tail_below = 1;
  EXPECT_EQ(texts(e.complete(none).global), (Strings{"red foxes jump"}));
}

TEST(MergeScore, WeighsFrequencyAgainstHowMuchOfTheInputMatched) {
  TempDir dir;
  Engine e(alphabet(), make_config(dir));
  ASSERT_TRUE(e.add_global("big red foxes jump high", 1).ok());
  ASSERT_TRUE(e.add_global("red foxes jump", 10).ok());
  ASSERT_TRUE(e.add_global("red foxes jumpy", 9).ok());
  ASSERT_TRUE(e.add_global("foxes juggle", 20).ok());

  auto r = request("big red foxes ju");
  r.typo = false;
  // specific first: the longest matches come first, whatever their frequency
  EXPECT_EQ(texts(e.complete(r).global),
            (Strings{"big red foxes jump high", "red foxes jump", "red foxes jumpy", "foxes juggle"}));
  // by score: 20 x 2/4 = 10, 10 x 3/4 = 7.5, 9 x 3/4 = 6.75, 1 x 4/4 = 1
  r.merge = CompleteRequest::Merge::Score;
  EXPECT_EQ(texts(e.complete(r).global),
            (Strings{"foxes juggle", "red foxes jump", "red foxes jumpy", "big red foxes jump high"}));
  r.n = 2;  // and cut to n
  EXPECT_EQ(texts(e.complete(r).global), (Strings{"foxes juggle", "red foxes jump"}));
}

TEST(Typo, RescuesAWordTypedOneLetterOffWhenNothingElseWasFound) {
  TempDir dir;
  Engine e(alphabet(), make_config(dir));
  ASSERT_TRUE(e.add_global("foxes juggernaut", 2).ok());
  ASSERT_TRUE(e.add_global("foxes jump", 1).ok());

  const std::vector<std::string> typed = {
      "foxes jugernaut",  // a letter missing
      "foxes juggerrnaut",  // a letter too many
      "foxes juggrenaut",   // two letters swapped
      "foxes juggurnaut",   // a letter replaced
  };
  for (const auto& t : typed) {
    auto r = request(t);
    const auto res = e.complete(r);
    ASSERT_EQ(texts(res.global), (Strings{"foxes juggernaut"})) << t;
    EXPECT_TRUE(res.global[0].fuzzy) << t;
    EXPECT_EQ(res.global[0].matched_words, 2u);
    r.typo = false;
    EXPECT_TRUE(e.complete(r).global.empty()) << t;
  }
  // it is a rescue: it adds nothing to what was found
  auto exact = request("foxes ju");
  const auto res = e.complete(exact);
  for (const auto& s : res.global) EXPECT_FALSE(s.fuzzy);
  // under three letters it does not try
  EXPECT_TRUE(e.complete(request("foxes jx")).global.empty());
}

TEST(Counters, SayWhatTheRequestsDid) {
  TempDir dir;
  Engine e(alphabet(), make_config(dir));
  fill_foxes(e);
  const auto before = e.stats();
  e.complete(request("foxes ju"));                       // with infix matches
  e.complete(request("Long ago red foxes ju"));          // the whole input finds nothing, the tail does
  e.complete(request("foxes jugernaut"));                // rescued by a one-letter-off match
  e.complete(request("nothing matches this at all"));    // nothing
  e.complete(request("red fo"));                         // a small subtree, scanned whole
  const auto after = e.stats();
  EXPECT_EQ(after.completes - before.completes, 5u);
  EXPECT_EQ(after.infix_requests - before.infix_requests, 2u);  // "foxes ju" and the long one
  EXPECT_EQ(after.fuzzy_requests - before.fuzzy_requests, 1u);
  EXPECT_EQ(after.no_result - before.no_result, 1u);
  EXPECT_GE(after.tail_requests - before.tail_requests, 2u);
  EXPECT_GE(after.tail_rescued - before.tail_rescued, 1u);
  EXPECT_GE(after.exact_scans - before.exact_scans, 1u);
}

// Lookups with every feature on run while writers add and remove queries: the inverted index, the
// hot lists and the per-thread buffers of complete() are read concurrently with their updates.
// Every answer must be well formed, and a restart must build the same index from the log.
TEST(InfixEngine, ConcurrentWritersAndReadersThenARestartBuildsTheSameIndex) {
  TempDir dir;
  EngineConfig cfg = make_config(dir);
  cfg.hot_prefix_top = 3;  // small lists: they overflow and lose members all the time
  cfg.hot_head_words = 4;
  const auto& words = vocabulary();

  const auto typed_text = [&](std::mt19937& rng) {
    std::string t;
    for (std::size_t i = 0, n = 1 + rng() % 3; i < n; ++i) t += words[rng() % words.size()] + " ";
    if (rng() % 2) t += std::string(1, "abc"[rng() % 3]);
    return t;
  };

  // what the infix and start lookups of one phrase gave (ids and kinds), the same for any index of the same queries
  const auto dump = [&](const Engine& e) {
    std::vector<std::string> out;
    for (const auto& w : words) {
      for (const char* partial : {"", "a", "b"}) {
        auto req = request(w + " " + partial, 50);
        req.tail = 0;
        req.typo = false;
        for (const auto& s : e.complete(req).global)
          out.push_back(w + "|" + partial + "|" + std::to_string(s.id) + (s.infix ? "i" : "s"));
      }
    }
    return out;
  };

  std::vector<std::string> maintained;
  std::atomic<int> bad{0};
  {
    Engine e(alphabet(), cfg);
    std::atomic<bool> writers_done{false};
    std::atomic<int> running{2}, readers_started{0};
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < 2; ++t) {
      threads.emplace_back([&, t] {
        std::mt19937 rng(300 + t);
        std::vector<QueryId> mine;
        while (readers_started < 3) std::this_thread::yield();
        for (int i = 0; i < 2000; ++i) {
          if (i % 8 == 0) std::this_thread::yield();
          if (rng() % 10 < 7 || mine.empty()) {
            std::string q;
            for (std::size_t k = 0, n = 1 + rng() % 5; k < n; ++k) q += (k ? " " : "") + words[rng() % words.size()];
            const auto r = e.add_global(q, 1 + rng() % 5);
            if (r.ok()) mine.push_back(r.id);
          } else {
            e.remove_global(mine[rng() % mine.size()]);
          }
        }
        if (--running == 0) writers_done = true;
      });
    }
    for (unsigned t = 0; t < 3; ++t) {
      threads.emplace_back([&, t] {
        std::mt19937 rng(400 + t);
        ++readers_started;
        for (int done = 0; !writers_done || done < 300; ++done) {
          std::this_thread::yield();
          auto req = request(typed_text(rng), 1 + rng() % 6);
          req.merge = rng() % 4 == 0 ? CompleteRequest::Merge::Score : CompleteRequest::Merge::Specific;
          const auto r = e.complete(req);
          std::set<QueryId> seen;
          for (const auto& s : r.global) {
            const bool well_formed =
                seen.insert(s.id).second && s.freq != 0 && !s.text.empty() && s.matched_words != 0 &&
                (!s.infix || (!s.completion.empty() && s.text.size() >= s.completion.size() &&
                              s.text.compare(s.text.size() - s.completion.size(), s.completion.size(), s.completion) == 0));
            if (!well_formed) ++bad;
          }
          if (r.global.size() > req.n) ++bad;
        }
      });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(bad.load(), 0);
    EXPECT_GT(e.stats().infix_requests, 0u);
    maintained = dump(e);
  }
  ASSERT_FALSE(maintained.empty());
  Engine reopened(alphabet(), cfg);  // the log replayed, the lists and the index built from scratch
  EXPECT_EQ(dump(reopened), maintained);
}
