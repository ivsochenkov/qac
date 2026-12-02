#include "qac/engine.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <list>
#include <unordered_map>
#include <unordered_set>

#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>


#include "qac/log.hpp"

namespace qac {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

const char* to_string(Status s) {
  switch (s) {
    case Status::Ok: return "ok";
    case Status::BadInput: return "bad_input";
    case Status::NotFound: return "not_found";
    case Status::Busy: return "busy";
    case Status::Unavailable: return "unavailable";
    case Status::Error: return "error";
  }
  return "?";
}

bool parse_snapshot_mode(const std::string& s, SnapshotMode& out) {
  if (s == "fork") out = SnapshotMode::Fork;
  else if (s == "inline") out = SnapshotMode::Inline;
  else return false;
  return true;
}

// ---------------------------------------------------------------- cache

class ResultCache {
 public:
  struct Entry {
    std::vector<Suggestion> hits;
    bool truncated = false;
  };

  ResultCache(std::size_t capacity, unsigned ttl_ms)
      : cap_(capacity), ttl_(std::chrono::milliseconds(ttl_ms)) {}

  bool get(const std::string& key, Entry& out) {
    if (cap_ == 0) return false;
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = map_.find(key);
    if (it == map_.end() || Clock::now() - it->second->at > ttl_) {
      if (it != map_.end()) {
        lru_.erase(it->second);
        map_.erase(it);
      }
      ++misses_;
      return false;
    }
    lru_.splice(lru_.begin(), lru_, it->second);
    out = it->second->entry;
    ++hits_;
    return true;
  }

  void put(std::string key, Entry entry) {
    if (cap_ == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = map_.find(key);
    if (it != map_.end()) {
      lru_.erase(it->second);
      map_.erase(it);
    }
    lru_.push_front(Node{key, std::move(entry), Clock::now()});
    map_[std::move(key)] = lru_.begin();
    while (map_.size() > cap_) {
      map_.erase(lru_.back().key);
      lru_.pop_back();
    }
  }

  bool enabled() const noexcept { return cap_ != 0; }

  void clear() {
    std::lock_guard<std::mutex> lock(mu_);
    lru_.clear();
    map_.clear();
  }

  std::uint64_t hits() const {
    std::lock_guard<std::mutex> lock(mu_);
    return hits_;
  }
  std::uint64_t misses() const {
    std::lock_guard<std::mutex> lock(mu_);
    return misses_;
  }

 private:
  struct Node {
    std::string key;
    Entry entry;
    Clock::time_point at;
  };
  std::size_t cap_;
  Clock::duration ttl_;
  mutable std::mutex mu_;
  std::list<Node> lru_;
  std::unordered_map<std::string, std::list<Node>::iterator> map_;
  std::uint64_t hits_ = 0;
  std::uint64_t misses_ = 0;
};

// ---------------------------------------------------------------- helpers

namespace {

std::uint32_t now_unix() { return static_cast<std::uint32_t>(std::time(nullptr)); }

struct Applied {
  bool ok = false;
  Index::AddOutcome out;
};

// The single place where a WAL record changes the index; used by live writes,
// crash recovery and optimize's catch-up, so all three behave identically.
Applied apply_record(Index& idx, const WalRecord& r) {
  Applied a;
  struct Visitor {
    Index& idx;
    Applied& a;
    void operator()(const wal::AddGlobal& m) const {
      const std::vector<std::string_view> views(m.words.begin(), m.words.end());
      a.out = idx.add_global(views, m.count);
      a.ok = true;
    }
    void operator()(const wal::AddUser& m) const {
      const std::vector<std::string_view> views(m.words.begin(), m.words.end());
      a.out = idx.add_user(m.user, views, m.count, m.timestamp, m.also_global);
      a.ok = true;
    }
    void operator()(const wal::RemoveGlobal& m) const { a.ok = idx.remove_global(m.id); }
    void operator()(const wal::RemoveUser& m) const { a.ok = idx.remove_user(m.user, m.id); }
  };
  std::visit(Visitor{idx, a}, r.message);
  return a;
}

// In a forked child: drop every inherited descriptor (client sockets, the
// listener, the epoll fd, locks) so the child does not keep connections open
// after the parent closes them.
void close_inherited_fds() {
#ifdef SYS_close_range
  if (::syscall(SYS_close_range, 3u, ~0u, 0u) == 0) return;
#endif
  const long max = std::min<long>(::sysconf(_SC_OPEN_MAX), 65536);
  for (long fd = 3; fd < max; ++fd) ::close(static_cast<int>(fd));
}

}  // namespace

// ---------------------------------------------------------------- lifecycle

Engine::Engine(const Alphabet& alphabet, EngineConfig config)
    : alphabet_(alphabet),
      cfg_(std::move(config)),
      text_(alphabet, cfg_.limits),
      started_(Clock::now()),
      cache_(std::make_unique<ResultCache>(cfg_.cache_entries, cfg_.cache_ttl_ms)) {
  if (cfg_.data_dir.empty()) throw std::runtime_error("data directory is not set");
  recover();
}

Engine::~Engine() {
  stop_background();
  try {
    if (wal_) wal_->sync_if_dirty();
  } catch (...) {
  }
}

std::string Engine::path(const char* name) const {
  return (fs::path(cfg_.data_dir) / name).string();
}

void Engine::recover() {
  dir_lock_ = std::make_unique<DirLock>(cfg_.data_dir);  // throws if owned elsewhere
  open_directory();
}

void Engine::open_directory() {
  std::error_code ec;
  // Leftovers of an interrupted snapshot are never valid.
  fs::remove(path("snapshot.tmp"), ec);
  fs::remove(path("snapshot.opt.tmp"), ec);

  const std::uint64_t fp = alphabet_.fingerprint();
  const std::string snap = path("snapshot.bin");
  if (fs::exists(snap)) {
    LoadedSnapshot loaded = read_snapshot(snap);
    if (loaded.info.alphabet_fingerprint != fp)
      throw std::runtime_error("snapshot " + snap + " was built with a different alphabet");
    idx_ = std::make_unique<Index>(std::move(loaded.index));
    snap_info_ = loaded.info;
    last_seq_ = loaded.info.last_seq;
    const auto s = idx_->stats();
    log_info("loaded snapshot " + snap + ": " + std::to_string(s.global_queries) +
             " global queries, " + std::to_string(s.user_entries) + " user entries, " +
             std::to_string(s.words) + " words, seq " + std::to_string(last_seq_));
  } else {
    idx_ = std::make_unique<Index>();
  }

  WalReader reader(cfg_.data_dir, fp, last_seq_);
  const auto res = reader.read_more([&](const WalRecord& r) { apply_record(*idx_, r); });
  recovered_records_ = res.delivered;
  if (res.delivered > 0)
    log_info("replayed " + std::to_string(res.delivered) + " WAL records");
  if (res.torn_tail) {
    log_warn("WAL " + res.torn_path + " ends with an incomplete record; discarding " +
             "the tail after byte " + std::to_string(res.torn_offset));
    if (res.torn_offset == 0)
      fs::remove(res.torn_path, ec);
    else
      fs::resize_file(res.torn_path, res.torn_offset, ec);
  }
  last_seq_ = reader.last_seq();
  enable_derived_data(*idx_);

  wal_ = std::make_unique<WalWriter>(cfg_.data_dir, fp, cfg_.fsync);
  wal_->open_segment(last_seq_ + 1);
}

// The index data that is derived from the queries, not saved: the hot lists and the inverted
// index. Built after a load or a restart, and for the index that optimize swaps in.
void Engine::enable_derived_data(Index& idx) const {
  const auto ms = [](Clock::time_point since) {
    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count());
  };
  if (cfg_.hot_prefix_letters != 0) {
    const auto t0 = Clock::now();
    idx.enable_hot_prefixes({cfg_.hot_prefix_letters, cfg_.hot_prefix_top, cfg_.hot_head_words});
    const auto s = idx.stats();
    log_info("hot-prefix table: " + std::to_string(s.hot_prefixes) + " lists, " + std::to_string(s.hot_entries) +
             " entries, " + ms(t0) + " ms");
  }
  if (cfg_.infix) {
    const auto t0 = Clock::now();
    idx.enable_infix_index(true);
    const auto s = idx.stats();
    log_info("inverted index: " + std::to_string(s.infix_postings) + " postings, " +
             std::to_string(s.infix_bytes >> 20) + " MiB, " + ms(t0) + " ms");
  }
}

void Engine::set_spell_fixer(std::shared_ptr<const SpellFixer> fixer) {
  std::lock_guard<std::mutex> lock(fixer_mu_);
  fixer_ = std::move(fixer);
}

bool Engine::has_spell_fixer() const {
  std::lock_guard<std::mutex> lock(fixer_mu_);
  return fixer_ != nullptr;
}

void Engine::start_background() {
  if (sync_thread_.joinable() || snapshot_thread_.joinable()) return;
  stop_ = false;

  sync_thread_ = std::thread([this] {
    if (cfg_.fsync != FsyncPolicy::Interval) return;
    const auto period = std::chrono::milliseconds(std::max(1u, cfg_.fsync_interval_ms));
    std::unique_lock<std::mutex> lock(bg_mu_);
    while (!stop_) {
      bg_cv_.wait_for(lock, period, [this] { return stop_.load(); });
      lock.unlock();
      try {
        wal_->sync_if_dirty();
      } catch (const std::exception& e) {
        log_error(std::string("WAL fsync failed: ") + e.what());
      }
      lock.lock();
    }
  });

  snapshot_thread_ = std::thread([this] {
    if (cfg_.snapshot_interval_s == 0 && cfg_.snapshot_wal_bytes == 0) return;
    auto last = Clock::now();
    std::unique_lock<std::mutex> lock(bg_mu_);
    while (!stop_) {
      bg_cv_.wait_for(lock, std::chrono::seconds(1), [this] { return stop_.load(); });
      if (stop_) break;
      lock.unlock();

      std::uint64_t seq = 0;
      {
        std::shared_lock<RWLock> rl(mu_);
        seq = last_seq_;
      }
      std::uint64_t snap_seq = 0;
      {
        std::lock_guard<std::mutex> il(info_mu_);
        snap_seq = snap_info_.last_seq;
      }
      const bool changed = seq != snap_seq;
      const bool due_time = cfg_.snapshot_interval_s != 0 && changed &&
                            Clock::now() - last >= std::chrono::seconds(cfg_.snapshot_interval_s);
      const bool due_size = cfg_.snapshot_wal_bytes != 0 && changed &&
                            wal_->total_bytes() >= cfg_.snapshot_wal_bytes;
      if (due_time || due_size) {
        const auto r = snapshot();
        if (r.ok())
          log_info("automatic snapshot at seq " + std::to_string(r.last_seq) + " (" +
                   std::to_string(r.file_bytes) + " bytes, " + std::to_string(r.duration_ms) + " ms)");
        else if (r.status != Status::Busy)
          log_error("automatic snapshot failed: " + r.message);
        last = Clock::now();
      }
      lock.lock();
    }
  });
}

void Engine::stop_background() {
  {
    std::lock_guard<std::mutex> lock(bg_mu_);
    stop_ = true;
  }
  bg_cv_.notify_all();
  if (sync_thread_.joinable()) sync_thread_.join();
  if (snapshot_thread_.joinable()) snapshot_thread_.join();
}

// ---------------------------------------------------------------- reads

namespace {

// The lookups of a complete() request (see there). Kept here so that their buffers can be reused.
struct Tier {
  std::size_t skip;     // tokens of the input (the typed one last) left out at the front
  std::size_t matched;  // tokens used
};
enum class Kind { Start, Infix, Fuzzy };
struct Lookup {
  Tier tier;
  Kind kind;
};

// One per thread: the working buffers of complete(), which keep their capacity from request to
// request, so that a lookup that is answered from a hot list allocates little more than its answer.
struct CompleteScratch {
  std::vector<std::string_view> words;
  std::vector<std::uint32_t> starts;
  std::vector<std::optional<WordId>> word_ids;
  std::vector<Tier> tiers;
  std::vector<Lookup> lookups;
  std::vector<WordId> ids, fuzzy_words;
};

bool listed(const std::vector<Suggestion>& list, QueryId id) {
  for (const auto& s : list)
    if (s.id == id) return true;
  return false;
}

}  // namespace

std::string Engine::render_query(const Index& idx, QueryId id, std::size_t from) const {
  std::size_t n = 0;
  const std::uint32_t* w = idx.query_words(id, n);
  std::string out;
  for (std::size_t i = from; i < n; ++i) {
    if (i > from) out.push_back(' ');
    out += alphabet_.decode_word(idx.word(w[i]));
  }
  return out;
}

CompleteResult Engine::complete(const CompleteRequest& req) const {
  const auto t0 = Clock::now();
  ++completes_;
  CompleteResult res;

  // Only the end of an over-long input is used (see TextProcessor::parse_typed). The buffers are
  // reused by every request this thread serves.
  thread_local ParsedText parsed;
  std::string detail;
  const ParseError pe = text_.parse_typed(req.query, parsed, &detail);
  if (pe != ParseError::None) {
    res.status = Status::BadInput;
    res.message = std::string(to_string(pe)) + (detail.empty() ? "" : ": " + detail);
    return res;
  }
  res.input_truncated = parsed.truncated;

  thread_local CompleteScratch sc;
  auto& words = sc.words;  // views into `parsed`, or into `fixed_store`
  words.assign(parsed.words.begin(), parsed.words.end());
  const std::string_view partial = parsed.partial;
  auto& starts = sc.starts;  // where each token starts in the input
  starts.assign(parsed.starts.begin(), parsed.starts.end());
  std::vector<std::string> fixed_store;                // corrected words (the views above point here)

  const std::size_t tail = req.tail;
  const std::size_t min_tail = tail == 0 ? 0 : std::clamp<std::size_t>(req.min_tail, 1, tail);

  if (req.correct) {
    std::shared_ptr<const SpellFixer> fixer;
    {
      std::lock_guard<std::mutex> lock(fixer_mu_);
      fixer = fixer_;
    }
    if (!fixer) {
      res.status = Status::Unavailable;
      res.message = "spell correction is not configured (start the server with --jamspell-model)";
      return res;
    }
    // Only complete words are corrected: the word being typed is unfinished. With the tail
    // fallback on, only the words a lookup can use are corrected: the last `tail` words of
    // the input, the word being typed among them. Earlier words are left as typed.
    const std::size_t room = tail == 0 ? words.size() : (partial.empty() ? tail : tail - 1);
    const std::size_t first = words.size() > room ? words.size() - room : 0;
    if (first < words.size()) {
      const std::vector<std::string_view> window(words.begin() + static_cast<std::ptrdiff_t>(first), words.end());
      try {
        const std::string fixed = fixer->fix(text_.render(window));
        std::vector<std::string> fixed_words;
        std::string fixed_partial;
        // A correction that leaves the alphabet or yields nothing is ignored.
        if (text_.parse_prefix(fixed + " ", fixed_words, fixed_partial) == ParseError::None &&
            fixed_partial.empty() && !fixed_words.empty() &&
            !std::equal(fixed_words.begin(), fixed_words.end(), window.begin(), window.end())) {
          fixed_store = std::move(fixed_words);
          if (fixed_store.size() != window.size()) {
            // The tokens of the window no longer correspond one to one: they all start where the window did.
            const std::uint32_t at = first < starts.size() ? starts[first] : 0;
            std::vector<std::uint32_t> moved(starts.begin(), starts.begin() + static_cast<std::ptrdiff_t>(first));
            moved.insert(moved.end(), fixed_store.size(), at);
            if (!partial.empty()) moved.push_back(starts.back());
            starts = std::move(moved);
          }
          words.erase(words.begin() + static_cast<std::ptrdiff_t>(first), words.end());
          for (const auto& w : fixed_store) words.emplace_back(w);
          std::string shown = text_.render(words);
          if (!partial.empty()) shown += " " + alphabet_.decode_word(partial);
          res.corrected = std::move(shown);
        }
      } catch (const std::exception& e) {
        log_warn(std::string("spell correction failed: ") + e.what());
      }
    }
  }

  std::shared_lock<RWLock> lock(mu_);
  const Index& idx = *idx_;

  auto& word_ids = sc.word_ids;
  word_ids.clear();
  for (const auto& w : words) word_ids.push_back(idx.find_word(w));

  // The tails, most specific first: the whole input, then its last `tail` words, one word
  // fewer each time, down to `min_tail`. The word being typed counts as the last word. A
  // tail as long as the input would repeat the first lookup and is left out.
  const std::size_t total = words.size() + (partial.empty() ? 0 : 1);
  auto& tiers = sc.tiers;
  tiers.clear();
  tiers.push_back({0, total});
  if (tail > 0 && total > 1) {
    for (std::size_t k = std::min(tail, total - 1); k >= min_tail; --k) {
      tiers.push_back({total - k, k});
      if (k == 1) break;
    }
  }
  const auto complete_words = [&](const Tier& t) { return words.size() - std::min(t.skip, words.size()); };
  // Where a suggestion of this tier starts replacing the input (see Suggestion::matched_from).
  const auto from_of = [&](const Tier& t) -> std::uint32_t {
    if (starts.empty() || (t.skip == 0 && !parsed.truncated)) return 0;
    return starts[std::min(t.skip, starts.size() - 1)];
  };

  // The lookups, in the order of their suggestions: for every tail its start-of-query matches,
  // then (if there is a complete word to anchor it) its infix matches; and, last of all, the
  // fuzzy ones.
  auto& lookups = sc.lookups;
  lookups.clear();
  const bool infix_on = req.infix && cfg_.infix && idx.infix_enabled();
  for (const Tier& t : tiers) {
    lookups.push_back({t, Kind::Start});
    if (infix_on && complete_words(t) >= 1) lookups.push_back({t, Kind::Infix});
  }
  if (req.typo && partial.size() >= 3)
    for (const Tier& t : tiers) lookups.push_back({t, Kind::Fuzzy});

  const bool score_mode = req.merge == CompleteRequest::Merge::Score;
  const bool avg = req.rank == Index::GlobalRank::AverageWordFrequency;
  const auto cache_key = [&](const Lookup& l) {
    std::string key;
    for (std::size_t i = std::min(l.tier.skip, words.size()); i < words.size(); ++i) {
      key.append(words[i]);
      key.push_back('\0');
    }
    key.push_back('\1');
    key.append(partial);
    key.push_back('\0');
    key += std::to_string(req.n);
    key.push_back('\2');
    key.push_back(static_cast<char>('0' + static_cast<int>(req.rank)));
    key.push_back(l.kind == Kind::Start ? '\3' : l.kind == Kind::Infix ? '\4' : '\5');
    return key;
  };

  // One scan budget for the whole request, however many lookups it takes.
  std::size_t global_budget = cfg_.scan.max_visited;
  std::size_t user_budget = cfg_.scan.max_user_visited;
  bool global_ran = false, user_ran = false;  // a scan has used the budget (the first always runs)
  bool truncated = false;
  auto& ids = sc.ids;
  auto& fuzzy_words = sc.fuzzy_words;
  fuzzy_words.clear();
  res.global.reserve(std::min<std::size_t>(req.n, 64));
  bool fuzzy_ready = false;
  bool first = true, tail_ran = false, first_found = false;

  for (const Lookup& L : lookups) {
    const Tier& t = L.tier;
    const bool is_first = first;
    const std::size_t below = std::max<std::size_t>(1, req.tail_below);
    const std::size_t cap_g = (is_first || score_mode) ? req.n : std::min(req.n, below);
    const std::size_t cap_u = is_first ? req.m : std::min(req.m, below);
    // The fuzzy lookups are a rescue, not a filler: they run only if nothing else found anything.
    const bool want_global = req.n > 0 && (L.kind == Kind::Fuzzy ? res.global.empty()
                                                                  : (score_mode || res.global.size() < cap_g));
    const bool want_user = req.user && req.m > 0 && res.user.size() < cap_u;
    if (!want_global && !want_user) {
      if (!first) break;  // nothing more is wanted from any later lookup either
    }
    const bool need_global = want_global;
    const bool need_user = want_user && L.kind == Kind::Start;
    if (!need_global && !need_user) continue;
    first = false;
    if (t.skip > 0) tail_ran = true;

    // A lookup with a word the index has never seen cannot match anything.
    ids.clear();
    bool known = true;
    for (std::size_t i = std::min(t.skip, words.size()); i < words.size(); ++i) {
      if (!word_ids[i]) {
        known = false;
        break;
      }
      ids.push_back(*word_ids[i]);
    }
    if (!known) continue;

    if (need_global) {
      const bool use_cache = cache_->enabled();
      std::string key;
      if (use_cache) key = cache_key(L);
      std::vector<Suggestion> hits;
      bool hits_truncated = false;
      ResultCache::Entry entry;
      if (use_cache && cache_->get(key, entry)) {
        hits = std::move(entry.hits);
        hits_truncated = entry.truncated;
      } else if (global_budget == 0 && global_ran) {
        truncated = true;  // the earlier lookups used it all
      } else {
        // An infix lookup has a smaller budget of its own (see ScanLimits::max_infix_visited).
        const std::size_t lookup_cap = L.kind == Kind::Infix ? std::min(cfg_.scan.max_visited, cfg_.scan.max_infix_visited)
                                                             : cfg_.scan.max_visited;
        const std::size_t granted = L.kind == Kind::Infix ? std::min(global_budget, cfg_.scan.max_infix_visited)
                                                          : global_budget;
        const bool whole_budget = granted == lookup_cap;
        Index::ScanLimits lim = cfg_.scan;
        lim.max_visited = granted;
        Index::ScanStats st;
        std::vector<Index::Hit> found;
        if (L.kind == Kind::Start) {
          found = idx.top_global(ids, partial, req.n, lim, st, req.rank);
        } else if (L.kind == Kind::Infix) {
          found = idx.top_infix(ids, partial, req.n, lim, st, req.rank);
        } else {
          if (!fuzzy_ready) {
            Index::ScanStats fs;
            fuzzy_words = idx.fuzzy_candidates(partial, static_cast<unsigned>(alphabet_.size()), cfg_.scan, fs);
            truncated = truncated || fs.truncated;
            fuzzy_ready = true;
          }
          found = idx.top_global_words(ids, fuzzy_words, req.n, lim, st, req.rank);
        }
        for (const auto& h : found) {
          Suggestion sg;
          sg.id = h.id;
          sg.text = render_query(idx, h.id);
          sg.freq = h.freq;
          if (avg) sg.score = h.average();
          sg.infix = L.kind == Kind::Infix;
          sg.fuzzy = L.kind == Kind::Fuzzy;
          if (sg.infix) sg.completion = render_query(idx, h.id, h.from);
          hits.push_back(std::move(sg));
        }
        global_ran = true;
        global_budget -= std::min(global_budget, st.scanned);
        if (st.hot) ++hot_lookups_;
        if (st.exact) ++exact_scans_;
        hits_truncated = st.truncated;
        // A lookup cut short by a budget that earlier lookups had already eaten into must not
        // stand in for the same lookup with a whole budget.
        if (use_cache && (whole_budget || !st.truncated))
          cache_->put(std::move(key), ResultCache::Entry{hits, st.truncated});
      }
      truncated = truncated || hits_truncated;
      for (auto& h : hits) {
        if (!score_mode && res.global.size() >= req.n) break;
        if (listed(res.global, h.id)) continue;  // already listed by a more specific lookup
        h.matched_words = static_cast<std::uint32_t>(t.matched);
        h.matched_from = from_of(t);
        res.global.push_back(std::move(h));
      }
    }

    if (need_user) {
      if (user_budget == 0 && user_ran) {
        truncated = true;
      } else {
        Index::ScanLimits lim = cfg_.scan;
        lim.max_user_visited = user_budget;
        Index::ScanStats st;
        for (const auto& h : idx.top_user(*req.user, ids, partial, req.m, lim, st)) {
          if (res.user.size() >= req.m) break;
          if (listed(res.user, h.id)) continue;
          Suggestion sg;
          sg.id = h.id;
          sg.text = render_query(idx, h.id);
          sg.freq = h.freq;
          sg.last_used = h.last_used;
          sg.matched_words = static_cast<std::uint32_t>(t.matched);
          sg.matched_from = from_of(t);
          res.user.push_back(std::move(sg));
        }
        user_ran = true;
        user_budget -= std::min(user_budget, st.scanned);
        truncated = truncated || st.truncated;
      }
    }
    if (is_first) first_found = !res.global.empty() || !res.user.empty();
  }

  if (score_mode) {
    // frequency x the share of the typed words that matched, halved for an infix and quartered
    // for a fuzzy match; equal scores by frequency, then by age of the query.
    const double typed = static_cast<double>(std::max<std::size_t>(total, 1));
    const auto score = [&](const Suggestion& s) {
      return static_cast<double>(s.freq) * (static_cast<double>(s.matched_words) / typed) *
             (s.infix ? 0.5 : 1.0) * (s.fuzzy ? 0.25 : 1.0);
    };
    std::stable_sort(res.global.begin(), res.global.end(), [&](const Suggestion& a, const Suggestion& b) {
      const double sa = score(a), sb = score(b);
      if (sa != sb) return sa > sb;
      if (a.freq != b.freq) return a.freq > b.freq;
      return a.id < b.id;
    });
    if (res.global.size() > req.n) res.global.resize(req.n);
  }

  if (tail_ran) ++tail_requests_;
  if (tail_ran && !first_found && (!res.global.empty() || !res.user.empty())) ++tail_rescued_;
  if (std::any_of(res.global.begin(), res.global.end(), [](const Suggestion& s) { return s.infix; })) ++infix_requests_;
  if (std::any_of(res.global.begin(), res.global.end(), [](const Suggestion& s) { return s.fuzzy; })) ++fuzzy_requests_;
  if (res.global.empty() && res.user.empty()) ++no_result_;

  res.truncated = truncated;
  res.took_us = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());
  return res;
}

// ---------------------------------------------------------------- writes

Result Engine::write_record(wal::Message message, AddResult* add) {
  std::unique_lock<RWLock> lock(mu_);

  // Cheap pre-check so that no-op removals do not bloat the log.
  const auto* remove_global = std::get_if<wal::RemoveGlobal>(&message);
  const auto* remove_user = std::get_if<wal::RemoveUser>(&message);
  const QueryId removed = remove_global ? remove_global->id : remove_user ? remove_user->id : kNoQuery;
  if ((remove_global || remove_user) && !idx_->query_alive(removed))
    return {Status::NotFound, "no query with id " + std::to_string(removed)};

  WalRecord rec;
  rec.seq = last_seq_ + 1;
  rec.message = std::move(message);
  try {
    wal_->append(rec);  // write-ahead: if this fails the operation did not happen
  } catch (const std::exception& e) {
    return {Status::Error, std::string("write-ahead log failure: ") + e.what()};
  }
  last_seq_ = rec.seq;

  Applied a;
  try {
    a = apply_record(*idx_, rec);
  } catch (const std::exception& e) {
    log_error(std::string("applying WAL record ") + std::to_string(rec.seq) + " failed: " + e.what());
    return {Status::Error, e.what()};
  }
  ++writes_;

  if (remove_global || remove_user) {
    cache_->clear();  // a removed query must not be served from the cache
    if (!a.ok) {
      return {Status::NotFound, remove_global
                                    ? "query " + std::to_string(removed) + " is not in the global pool"
                                    : "query " + std::to_string(removed) + " is not in the user's history"};
    }
  }
  if (add != nullptr) {
    add->id = a.out.id;
    add->freq = a.out.freq;
    add->created = a.out.created;
  }

  if (wal_->segment_bytes() >= cfg_.wal_segment_bytes) {
    try {
      wal_->open_segment(last_seq_ + 1);
    } catch (const std::exception& e) {
      log_warn(std::string("WAL rotation failed: ") + e.what());
    }
  }
  return {};
}

AddResult Engine::add_global(std::string_view query, std::uint32_t count) {
  AddResult r;
  if (count == 0) {
    r.status = Status::BadInput;
    r.message = "count must be positive";
    return r;
  }
  wal::AddGlobal rec;
  rec.count = count;
  std::string detail;
  const ParseError pe = text_.parse_query(query, rec.words, &detail);
  if (pe != ParseError::None) {
    r.status = Status::BadInput;
    r.message = std::string(to_string(pe)) + (detail.empty() ? "" : ": " + detail);
    return r;
  }
  r.text = text_.render(rec.words);
  static_cast<Result&>(r) = write_record(std::move(rec), &r);
  return r;
}

AddResult Engine::add_user(std::uint32_t user, std::string_view query, std::uint32_t count,
                           bool also_global) {
  AddResult r;
  if (count == 0) {
    r.status = Status::BadInput;
    r.message = "count must be positive";
    return r;
  }
  wal::AddUser rec;
  rec.user = user;
  rec.count = count;
  rec.timestamp = now_unix();
  rec.also_global = also_global;
  std::string detail;
  const ParseError pe = text_.parse_query(query, rec.words, &detail);
  if (pe != ParseError::None) {
    r.status = Status::BadInput;
    r.message = std::string(to_string(pe)) + (detail.empty() ? "" : ": " + detail);
    return r;
  }
  r.text = text_.render(rec.words);
  static_cast<Result&>(r) = write_record(std::move(rec), &r);
  return r;
}

Result Engine::remove_global(QueryId id) {
  return write_record(wal::RemoveGlobal{id}, nullptr);
}

Result Engine::remove_user(std::uint32_t user, QueryId id) {
  return write_record(wal::RemoveUser{user, id}, nullptr);
}

// ---------------------------------------------------------------- maintenance

MaintenanceResult Engine::snapshot() { return run_maintenance(false); }
MaintenanceResult Engine::optimize() { return run_maintenance(true); }

MaintenanceResult Engine::run_maintenance(bool compact) {
  MaintenanceResult res;
  std::unique_lock<std::mutex> maint(maint_mu_, std::try_to_lock);
  if (!maint.owns_lock()) {
    res.status = Status::Busy;
    res.message = "another snapshot or optimize is already running";
    return res;
  }
  maint_running_ = true;
  struct Reset {
    std::atomic<bool>& flag;
    ~Reset() { flag = false; }
  } reset{maint_running_};

  const auto t0 = Clock::now();
  const std::uint64_t fp = alphabet_.fingerprint();
  const std::string tmp = path(compact ? "snapshot.opt.tmp" : "snapshot.tmp");
  const std::string final_path = path("snapshot.bin");
  std::error_code ec;

  try {
    std::uint64_t seq = 0;
    SnapshotInfo info;

    if (cfg_.snapshot_mode == SnapshotMode::Inline) {
      // Stop-the-world: simple and portable, but blocks all requests meanwhile.
      std::unique_lock<RWLock> lock(mu_);
      seq = last_seq_;
      res.dead_queries_before = idx_->stats().dead_queries;
      wal_->open_segment(seq + 1);
      if (compact) {
        Index compacted = idx_->compacted();
        info = write_snapshot(tmp, compacted, seq, fp);
        fs::rename(tmp, final_path);
        fsync_directory(cfg_.data_dir);
        enable_derived_data(compacted);
        idx_ = std::make_unique<Index>(std::move(compacted));
        cache_->clear();
      } else {
        info = write_snapshot(tmp, *idx_, seq, fp);
        fs::rename(tmp, final_path);
        fsync_directory(cfg_.data_dir);
      }
    } else {
      // The child sees the index exactly as it is at fork time (copy on write),
      // while the parent keeps serving requests.
      pid_t pid = -1;
      {
        std::unique_lock<RWLock> lock(mu_);
        seq = last_seq_;
        res.dead_queries_before = idx_->stats().dead_queries;
        wal_->open_segment(seq + 1);  // records after `seq` go to a new segment
        pid = ::fork();
        if (pid < 0) throw_errno("fork");
        if (pid == 0) {
          int code = 2;
          try {
            close_inherited_fds();
            if (compact) {
              const Index compacted = idx_->compacted();
              write_snapshot(tmp, compacted, seq, fp);
            } else {
              write_snapshot(tmp, *idx_, seq, fp);
            }
            code = 0;
          } catch (...) {
          }
          ::_exit(code);  // no destructors, no atexit handlers
        }
      }

      int status = 0;
      while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) throw_errno("waitpid");
      }
      if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("snapshot child process failed");

      if (!compact) {
        info.alphabet_fingerprint = fp;
        info.last_seq = seq;
        info.created_unix = now_unix();
        info.file_bytes = fs::file_size(tmp);
        fs::rename(tmp, final_path);
        fsync_directory(cfg_.data_dir);
      } else {
        // Load the compacted copy, bring it up to date with the writes that
        // happened meanwhile, then swap it in.
        LoadedSnapshot loaded = read_snapshot(tmp);
        if (loaded.info.last_seq != seq) throw std::runtime_error("optimized snapshot has wrong sequence");
        auto fresh = std::make_unique<Index>(std::move(loaded.index));
        info = loaded.info;
        enable_derived_data(*fresh);  // before the catch-up: the writes below keep it current

        WalReader tail(cfg_.data_dir, fp, seq);
        const auto apply = [&](const WalRecord& r) { apply_record(*fresh, r); };
        for (int pass = 0; pass < 100; ++pass) {
          if (tail.read_more(apply).delivered < 1000) break;  // close enough: finish under the lock
        }
        {
          std::unique_lock<RWLock> lock(mu_);
          const auto last = tail.read_more(apply);  // nothing can be appended now
          if (last.torn_tail || tail.last_seq() != last_seq_)
            throw std::runtime_error("optimize catch-up did not reach the end of the log");
          idx_ = std::move(fresh);
          cache_->clear();
        }
        fs::rename(tmp, final_path);
        fsync_directory(cfg_.data_dir);
      }
    }

    wal_->prune_covered_by(seq);
    {
      std::lock_guard<std::mutex> il(info_mu_);
      snap_info_ = info;
    }
    res.last_seq = seq;
    res.file_bytes = info.file_bytes;
  } catch (const std::exception& e) {
    fs::remove(tmp, ec);
    res.status = Status::Error;
    res.message = e.what();
    log_error(std::string(compact ? "optimize" : "snapshot") + " failed: " + e.what());
  }
  res.duration_ms = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count());
  return res;
}

// ---------------------------------------------------------------- stats

EngineStats Engine::stats() const {
  EngineStats s;
  {
    std::shared_lock<RWLock> lock(mu_);
    s.index = idx_->stats();
    s.last_seq = last_seq_;
  }
  s.wal_bytes = wal_->total_bytes();
  {
    std::lock_guard<std::mutex> il(info_mu_);
    s.snapshot_seq = snap_info_.last_seq;
    s.snapshot_bytes = snap_info_.file_bytes;
    s.snapshot_unix = snap_info_.created_unix;
    s.recovered_records = recovered_records_;
  }
  s.cache_hits = cache_->hits();
  s.cache_misses = cache_->misses();
  s.completes = completes_.load();
  s.hot_lookups = hot_lookups_.load();
  s.exact_scans = exact_scans_.load();
  s.tail_requests = tail_requests_.load();
  s.tail_rescued = tail_rescued_.load();
  s.infix_requests = infix_requests_.load();
  s.fuzzy_requests = fuzzy_requests_.load();
  s.no_result = no_result_.load();
  s.writes = writes_.load();
  s.maintenance_running = maint_running_.load();
  s.uptime_s = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - started_).count());
  return s;
}

}  // namespace qac
