# qac — query autocomplete
![[q]QAC](qac.png "[q]QAC")

A C++17 library and REST server that completes what a user is typing from a pool of
past queries: the **global** pool (what everybody searches) and the **user's own
history**, ranked by frequency. Built for hundreds of millions of queries, UTF-8 text,
and updates while the server runs.

* Dictionary and query index on a **hat-trie** (your fork, taken from the JamSpell submodule: `third_party/jamspell/third_party/hat-trie`).
  Every word is a `std::uint32_t` id; a query is a sequence of ids.
* **Boost.Tokenizer** segments the input without copying strings (the token type is a view into
  the decoded text, as in the fork's `TTokenizer`); a **custom alphabet** (≤255 letters, one byte
  per letter, case/accent folding) normalises it.
* **Matches inside queries** through a positional inverted index, a **one-letter-off rescue**
  for the word being typed, and precomputed lists for the most expensive lookups.
* **Boost.Asio / Beast** HTTP server: I/O threads plus a separate worker `thread_pool`.
* **Snapshot + write-ahead log** persistence with crash recovery; log records are small message
  structs written with cereal.
* **Spell correction** through your JamSpell fork (`FixFragment`; always built in, used
  when the server is started with `--jamspell-model` and a request asks for it).
* CMake build, one git submodule (JamSpell, with its own submodules), `flake.nix`.
  C++17, Boost ≥ 1.75.

## Build

```sh
git submodule update --init --recursive     # JamSpell (branch master) and the submodules nested in it
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build -j2
```

| option | default | |
|---|---|---|
| `QAC_BUILD_TESTS` | ON | GoogleTest suite |
| `QAC_BUILD_BENCH` | ON | `qac_bench` |
| `QAC_SANITIZE` | OFF | AddressSanitizer + UBSan |

**Third-party code.** JamSpell is required, and so is everything it brings: there is one
submodule, `third_party/jamspell` (the `master` branch of
<https://github.com/ivsochenkov/JamSpell>), and qac builds against the submodules nested in it,
so that JamSpell and qac are compiled from the same copy of each:

```
third_party/jamspell                          spell correction
  third_party/hat-trie                        the index (header-only)
    third_party/array-hash                    hat-trie's buckets (header-only)
      third_party/cereal                      snapshot serialization (header-only)
  third_party/robin-map                       used by JamSpell (header-only)
```

`.gitmodules` has `branch = master` for it. To move to the current master of the fork:
`git submodule update --init --remote third_party/jamspell && git submodule update --init --recursive`,
then commit the new submodule revision. CMake stops with a message naming the missing file if a
submodule is not checked out.

Dependencies besides the submodules: Boost ≥ 1.75 (`program_options`, `json` and `locale`;
Asio, Beast, Tokenizer, Interprocess are header-only), and for the tests an installed
GoogleTest (`find_package(GTest)`, as in the fork: Debian/Ubuntu `libgtest-dev`, Nix `gtest`).

**Compilers.** GCC 13 builds everything. Clang was not tried with the current JamSpell
`master`; with the earlier revision of the fork Clang 18 failed *inside the fork*
(`spell_corrector.cpp`, `lang_model.cpp`: a `boost::container::string` is passed where
`const std::string&` is expected, which libstdc++ tolerates and Clang rejects). The fork is
treated as an untouched external dependency, so if that is still so it needs a fix there; use
GCC until it is checked.

**The fork's own build.** JamSpell `master` builds from a fresh checkout since `edd24bb` (earlier
revisions added a non-existent array-hash include path, which this project used to work around in
`cmake/jamspell`; the workaround is gone). Use `edd24bb` or newer.

**JamSpell needs the `ru_RU.UTF-8` locale** on the machine that loads the model (the fork
constructs `std::locale("ru_RU.UTF-8")`), and on the machine that builds and tests qac (the
test suite trains a small model). Debian/Ubuntu: `locale-gen ru_RU.UTF-8`. Nix: the flake sets
`LOCALE_ARCHIVE` for you. `qac` reports this with an actionable message.

### Nix

```sh
nix build .                      # qac (also: .#qac-clang)
nix run . -- serve --data-dir ./data
nix develop                      # dev shell with the toolchain and LOCALE_ARCHIVE
```

All third-party code is one flake input, the `master` branch of the JamSpell fork fetched
together with its submodules (`git+https://…/JamSpell?ref=master&submodules=1`; a `github:`
input would not contain the submodules). `nix flake lock` pins its commit in `flake.lock`
(there is none in the repository yet), `nix flake update jamspell` moves it to the current
master. GoogleTest is nixpkgs' `gtest`. A NixOS module is provided (`nixosModules.default`,
`services.qac.enable = true;`).

> **Not verified:** the Nix files could not be built in the environment they were written
> in (no Nix, no access to nixpkgs). The change to a single `git+https` input with
> `submodules=1` in particular has not been evaluated, so the first real `nix build` may need
> small fixes.

## Quick start

```sh
./build/qac train data/sample_queries.txt --data-dir ./qac-data
./build/qac serve --data-dir ./qac-data --port 8080
# open http://localhost:8080/ for the demo page
curl 'localhost:8080/v1/complete?q=weather+n'
```

`qac` looks for the alphabet in `--alphabet`, `$QAC_ALPHABET`, `<prefix>/share/qac/alphabet.txt`
and finally the bundled `data/alphabet.txt`.

## Commands

| command | |
|---|---|
| `qac train` | build a data directory from a file, one query per line (`query` or `query<TAB>count`) |
| `qac serve` | run the REST server |
| `qac complete` | look a query up from the command line (server must be stopped) |
| `qac inspect` | show what a data directory contains |
| `qac optimize` | compact a data directory offline |

`qac <command> --help` lists every option (Boost.Program_options).

### Train mode

Reads the file line by line and writes a snapshot. It deliberately bypasses the WAL: the
index is built in memory and written once (≈400k queries/s on one core in the benchmark).
Malformed lines (characters outside the alphabet, too long, bad UTF-8, a zero or oversized
count) are skipped and reported with their line numbers. An existing data directory is only
replaced with `--overwrite`. A trailing `<TAB><digits>` is the count; use `--no-counts` if
tabs followed by digits are part of your queries.

**Speed.** On 1M lines of 3.5 words (one core, warm; `train1m` style data, vocabulary 100k):
about 3.2 s and 1.5M heap allocations (237 MB allocated over the run), where it was 3.6-3.9 s and
5.1M allocations (405 MB). Tokenizing and encoding takes 0.25 s including reading (was 0.42 s)
and allocates nothing: one `ParsedText` is reused for every line, the token type of Boost.Tokenizer
is a view into the decoded text, character classes are one table read, and the words are encoded
straight into one buffer. The index insert reuses its scratch vectors and descends the trie once
per query instead of twice. The snapshot is checksummed with the CRC32C instruction where there
is one. Peak memory is unchanged (134 MiB). What is left is the insertion into the hat-trie
(about 85% of the time); `docs/PROPOSALS.md` says what was and was not worth trying there.

## REST API

| | |
|---|---|
| `GET /v1/complete?q=<text>[&n=10][&user=<id>&m=5][&correct=1][&rank=avg_word_freq][&tail=3][&min_tail=2][&tail_below=n][&infix=1][&typo=1][&merge=specific\|score]` | top-N global + top-M from the user's history |
| `POST /v1/queries` `{"query":"…","count":1}` | add to the global pool |
| `POST /v1/users/{user}/queries` `{"query":"…","count":1,"also_global":false}` | add to a user's history |
| `DELETE /v1/queries/{id}` | remove from the global pool |
| `DELETE /v1/users/{user}/queries/{id}` | remove from one user's history |
| `POST /v1/snapshot` | persist now and truncate the WAL |
| `POST /v1/optimize` | compact dictionary and tables, replace the snapshot |
| `GET /v1/stats`, `GET /healthz`, `GET /` | statistics, liveness, demo page |

`user` and query ids are `uint32`. A query id is stable and never reused. `count` defaults to 1.

```
$ curl 'localhost:8080/v1/complete?q=new+york+&n=2&user=42&m=2'
{"global":[{"id":7,"text":"new york times","freq":720,"matched_words":2},{"id":8,"text":"new york pizza","freq":380,"matched_words":2}],
 "user":[{"id":131,"text":"new york marathon","freq":3,"last_used":1795118145,"matched_words":2}],
 "truncated":false,"took_us":18}
```

* `q` is required (it may be empty: then only the user's history is returned).
  The last word is treated as *being typed* unless the text ends with a separator.
* `correct=1` spell-corrects the **complete** words (never the one being typed) and
  reports the corrected text in `corrected`. It is off by default and answers `501` when
  the server has no model.
* Whole queries are ranked by frequency (ties: older id first; for users: more recent first).
* `rank=avg_word_freq` re-ranks the **global** candidates (the top-N) by the *mean frequency of
  the words each candidate consists of*; `rank=frequency` (the default) is the plain order above.
  See *Ranking by mean word frequency* below. The user's list is not affected.
* `tail` and `min_tail` control the fallback for long inputs (see *Long inputs: the tail
  fallback*), `infix` the matches inside queries (*Matches inside queries*), `typo` the
  one-letter-off rescue (*Typo rescue*), `tail_below` and `merge` how the lookups are put together
  (*Putting the lookups together*). `input_truncated: true` appears when the input was longer
  than the limits and only its end was used.
* Every suggestion says what it matched: `matched_words` (how many of the last words of the input),
  `matched_from` (where in the input the match starts, in Unicode code points) and, for a match
  inside a query, `infix: true` and `completion`; for a one-letter-off match `fuzzy: true`.
  **To apply a suggestion**, keep the input before `matched_from` and put `completion` (if there
  is one, else `text`) in place of the rest. The demo page does exactly that. (A JavaScript client
  counts code points with `Array.from(input)`.)
* `truncated: true` means a scan budget ran out (see *Limits*), so the list may be approximate.
* Errors are JSON `{"error":"bad_request","message":"…"}` with `400` (malformed input,
  including characters outside the alphabet), `404`, `405`, `409` (maintenance already
  running), `413`, `501`.
* Malformed queries are **rejected whole** on every endpoint; nothing is partially stored. For
  `/v1/complete` an over-long input is not malformed: only its end is used (see below).

## Long inputs: the tail fallback

A stored query is matched as a *prefix* of what was typed, so a long input such as
`Long time ago far in the Galaxy red foxes ju` finds nothing even though `red foxes jump across
the trees` and `foxes juggernaut` are in the pool. With the fallback, a lookup that finds fewer
than N (global) or M (user) suggestions is retried with only the **last words** of the input,
the word being typed included:

| step | looks up | finds |
|---|---|---|
| 1 | the whole input | nothing |
| 2 | the last `tail` words (3): `red foxes ju` | `red foxes jump across the trees` |
| 3 | one word fewer, down to `min_tail` (2): `foxes ju` | `foxes juggernaut` |

```
$ curl -G localhost:8080/v1/complete --data-urlencode 'q=Long time ago  far in the Galaxy red foxes ju'
{"global":[{"id":122,"text":"red foxes jump across the trees","freq":5,"matched_words":3},
           {"id":123,"text":"foxes juggernaut","freq":2,"matched_words":2}],"user":[],"truncated":false,"took_us":54}
```

* **Parameters.** `tail` (default 3, 0 switches the fallback off, at most 32) is the longest
  shorter lookup; `min_tail` (default 2, 1 … `tail`) the shortest. Server-wide defaults:
  `qac serve --tail N --min-tail N`; CLI: `qac complete --tail N --min-tail N`. A `min_tail`
  larger than `tail` is a `400`, except that the *default* floor yields to an explicit short
  `tail` (`tail=1` alone works). A tail as long as the whole input would repeat step 1 and is
  skipped, so a two-word input never falls back below two words with the defaults.
* **Order and top-up.** Suggestions of the more specific lookup come first; each shorter lookup
  only fills the places that are left, and a query is listed once, at its most specific match.
  So a rare 3-word match is listed before a very frequent 2-word one: the ranking is by
  specificity first, then (within a lookup) by the usual ranking.
* **`matched_words`.** How many trailing words of the input the suggestion matches (the whole
  input for an ordinary lookup). A client that applies the suggestion should replace exactly
  those words and keep the rest of what the user typed; the words are counted the way the
  server counts them (whitespace and the alphabet's `@separators`). The demo page does that.
* **Unknown words.** A lookup that contains a word the index has never seen is skipped, not
  fatal: before, one unknown or misspelled word anywhere in the input meant no answer at all.
* **Both lists.** The user's history list falls back the same way, independently of the global
  one.
* **Over-long input.** `/v1/complete` no longer answers `400` for an input over 32 words or
  1024 bytes: only the end is used (cut at a character boundary, a half-cut first word is
  dropped) and `input_truncated` is set. What is cut off is not validated; what is kept still
  is, and a malformed kept part is still a `400`. Storing queries stays strict.
* **Cost.** Each extra lookup is a real scan, but one scan budget (`--max-visited`,
  `--max-user-visited`) is shared by all the lookups of a request, so the worst case does not
  grow with the number of steps; if it runs out, the remaining steps are skipped and
  `truncated` is set. The matches inside queries and the rescue below count against the same budget.
  Each step has its own cache entry, so the same last words typed after different beginnings are
  served from the cache. A lookup whose complete words start no stored query costs one trie
  probe, not a dictionary scan.
* **Spell correction.** With `correct=1` only the words a lookup can use are corrected: the
  last `tail` words of the input (the one being typed among them). Earlier words stay as typed.
  With `tail=0` all complete words are corrected, as before.
* **What it does not do on its own.** The lookups above match stored queries that *start with*
  the words: `foxes ju` finds `foxes juggernaut`, not `the quick foxes jump`. That is what the next
  section adds.

## Matches inside queries: the inverted index

With `infix=1` (the default; `qac serve --no-infix` builds no index and spends nothing) a lookup
also finds the stored queries that **contain** the typed words after their first word: `foxes ju`
finds `the quick foxes jump`. The typed words have to occur consecutively and in order, and the
word being typed is a prefix of the word right behind them (or, for a text ending in a
separator, nothing has to follow).

* **Order.** For every tail length (see *Long inputs*) the start-of-query matches come first, the
  matches inside queries behind them, each group by frequency; a query is listed once, at its
  most specific match. Every suggestion of this kind has `infix: true`, the words of the query
  from where the typed words matched in `completion` (`foxes jump` for the example), and the whole
  query in `text`. `matched_from` tells where the matched part of the input starts.
* **The structure.** For every word a list of `(query id u32, position u8)`, 5 bytes per word
  occurrence, appended when a query is created (ids only grow, so a list stays sorted), and one
  frequency (u32) per query. A query that has left the pool is skipped by its frequency; one
  that comes back gets a new id. **The rarest word of the typed phrase drives the scan**: its list
  is read, a posting is skipped if the query is not in the pool, otherwise the query's word ids are
  read and the phrase and the word behind it are checked. The scan is bounded by `--max-visited`
  (postings read), shared with the other lookups of the request, and sets `truncated`; the
  answer is exact if the list was read whole.
* **Derived data.** Not saved: built with one pass over the queries at start-up (after the log is
  replayed) and for the index that `optimize` swaps in, and kept current by every write.
* **Memory** (1M synthetic queries, 3.5 words each, allocator-measured): the inverted index is
  about 22 bytes per query (6.6 MiB for the 300k-query benchmark; 17 MiB per million when the
  lists are exactly sized). The alternative that was measured first, storing every word suffix
  (or every window of up to three words) of every query as extra trie keys, costs 126–131 MiB per
  million queries on top of the 70 MiB of the query trie, because the cost is the number of
  entries, not their length; it would have been faster to search and about 6–8 times larger.
* **Limits.** Only the global list is searched this way (a user's history is small and is
  scanned for the start of queries only). There has to be at least one complete word to anchor
  the phrase: a lone word being typed (`min_tail=1`) is looked up from the start of queries only.
  Positions are stored for the first 255 words of a query.

## Typo rescue

If a lookup of the global list found **nothing at all** and the word being typed has at least three
letters, the lookups are repeated with that word changed by one letter: one deleted, two
neighbours swapped, one replaced, or one added (any letter of the alphabet). The dictionary words
that start with such a form (the most frequent first, at most `--max-candidates`) are looked up
under the complete words of each tail, and the suggestions have `fuzzy: true`. It is a rescue, not a
filler: it never adds to suggestions that were found, and it is bounded by 2000 dictionary
probes (`truncated` if that is not enough). `typo=0` (or `qac serve --no-typo`, which makes that the
default) switches it off. Words typed wrongly *before* the last one are the business of
`correct=1`.

## Putting the lookups together

A request is a sequence of lookups: for each tail length its start-of-query matches, then its
inside matches; then, if nothing was found, the one-letter-off ones.

* **Specific first** (the default): the earlier lookups come first and the later ones only fill
  what is left; after the first lookup the others run only while fewer than `min(n, tail_below)`
  suggestions were found (`tail_below` defaults to `n`; `1` means "only if nothing was found";
  the user list has the same rule with `m`).
* **`merge=score`**: every lookup is run and the suggestions are ordered by *frequency × matched
  words / typed words*, halved for a match inside a query and quartered for a one-letter-off
  one. A frequent query that matched a little can then precede a rare one that matched everything.

## Hot-prefix table

Partial first words of one or two letters (`a`, `we`) are the most expensive lookups: there is
nothing before them to narrow the scan, so they walk tens of thousands of entries and are
approximate (`truncated`). The index keeps a **precomputed top list for each such prefix**
(`--hot-prefix-letters 2`, `--hot-prefix-top 100`):

* It is used when nothing but one partial first word of up to `--hot-prefix-letters` letters
  is typed, or one **complete first word with nothing after it** (`weather `) if that word is one
  of the `--hot-head-words` (default 1000) that start the most queries (chosen when the table is
  built; 0 = no such lists), and `n` is at most `--hot-prefix-top`. Everything else is scanned as
  before.
* **`rank=avg_word_freq`** is answered from the same lists, among their queries: exact if a list
  holds the whole set, otherwise the best of the most frequent ones, reported as `truncated`.
* The answer is **exact** and nothing is scanned (`truncated` is false). The scan it replaces
  considers 64 dictionary words and a visit budget. Ties are broken the same way (older id first).
* It is derived data, built with one pass over the query trie at start-up, after a restart and
  after `optimize`, never saved. Writes keep it current inside `add_global`,
  `add_user(also_global)` and `remove_global`, under the engine's write lock, so readers need no
  lock of their own. Each list holds twice `--hot-prefix-top` entries; if removals shorten a list
  below what a request asks for, that lookup falls back to the scan (never to a wrong answer)
  until a rebuild or a better query refills it.
* The tail fallback with `min_tail=1` ends in exactly this lookup (the word being typed alone),
  which is what makes that setting affordable.
* The table is a `tsl::robin_map` keyed by prefix (or by word id for the first words).
* `GET /v1/stats` reports `hot_lookups`, `hot_prefixes` and `hot_entries`. `--hot-prefix-letters 0`
  switches it off. `qac complete` (one-off lookups) never builds it.
* Memory: 8 bytes × 2 × `--hot-prefix-top` per prefix (1.6 KiB by default); there is one list
  for each distinct 1…`--hot-prefix-letters` letter beginning of a first word that occurs in the
  data (46 in the benchmark, 84 in the sample data). Start-up cost: one pass over all queries,
  about 0.1 µs each.

Measured with `qac_bench` on 300k synthetic queries (vocabulary 100k, GCC 13, **one** core and
one thread, cache off; not comparable with the table in *Limits*, which was measured on another
machine with other settings). Lookups of 1-2 letters of a first word (`--short-partials`):

| | lookups/s | p50 | p99 | `truncated` |
|---|---|---|---|---|
| frequency ranking, scan (`--hot-prefix-letters 0`) | 1.5k | 440 µs | 2.1 ms | 100% |
| frequency ranking, hot lists | 570k | 1.4 µs | 2.8 µs | 0% |
| `rank=avg_word_freq`, scan | 0.55k | 1.24 ms | 6.4 ms | 100% |
| `rank=avg_word_freq`, hot lists | 89k | 8.8 µs | 43 µs | 100% (approximate: the lists do not hold the whole set) |

The features that find more than the start of a query, on the same data:

| lookups | features | lookups/s | p50 | p99 | no result |
|---|---|---|---|---|---|
| normal mix (prefixes of stored queries) | start of query only | 13.3k | 14.5 µs | 885 µs | 0% |
| | all (inside matches, rescue) | 6.8k | 22.6 µs | 1.7 ms | 0% |
| 5 random known words in front | start of query only | 28.6k | 10.3 µs | 254 µs | 42.9% |
| | + inside matches | 9.4k | 19.9 µs | 1.6 ms | 31.7% |
| | + rescue | 5.8k | 42.7 µs | 1.8 ms | 31.2% |
| typed from the middle of a query (`--inside`) | start of query only | 13.1k | 40.6 µs | 378 µs | 38.7% |
| | + inside matches | 5.4k | 61 µs | 2.0 ms | 0.0% |

The inverted index is 6.6 MiB of the 56 MiB resident set here (49 MiB without it) and adds 0.03-0.1 s
to the start-up of this 300k-query index. The inside matches are what costs the lookups/s: the
posting list of the rarest typed word is read in full. What finds a result for the 31% that remain
in the junk-word rows is not a feature but a longer input: their last three words still include
the unrelated ones, because the real part of the input was shorter than that. The normal mix is
faster than before these features existed (11.5k/s) because of the exact subtree scans and the head
lists (`exact subtree scans`, `hot lookups` in the benchmark's last line).

## Persistence and operation

* **One owner per data directory** (`LOCK`, a kernel file lock that dies with the process).
* Every write is appended to the **WAL** (`wal-*.log`, CRC-protected records, fsync policy
  `always | interval (100 ms) | never`) *before* it is applied. A record is a small struct per kind
  of write (`wal::AddGlobal`, `AddUser`, `RemoveGlobal`, `RemoveUser`, a `std::variant`) written
  with cereal's binary archive, so the bytes are native-endian and not portable; the segment
  header carries a byte-order probe and refuses a log from a machine of the other order. Logs of
  the older format (`QACWAL01`) are **not read**: the server stops with a message that says so.
  Start the previous version once and let it take a snapshot (or remove the segments if the latest
  snapshot already covers them), then start this one. After a crash the snapshot is
  loaded and the WAL replayed; a torn tail record is discarded, damage elsewhere is an error.
* **Snapshots** (`snapshot.bin`, cereal binary + CRC-32C, verified before parsing) are written
  every 15 minutes, when the WAL reaches 1 GiB, on `SIGTERM`/`SIGINT` and on
  `POST /v1/snapshot`; covered WAL segments are then deleted. With `--snapshot-mode fork`
  (default) a forked child serializes a copy-on-write view, so neither readers nor writers
  wait; `inline` stops the world instead.
* **`optimize`** builds a compacted instance (dead queries and words dropped), catches up with
  writes that arrived meanwhile, swaps it in and replaces the snapshot file. It needs roughly
  twice the memory while it runs.
* A small LRU+TTL **cache** serves repeated global lookups (2 s staleness at most;
  removals clear it immediately).
* Each record reaches the operating system (one unbuffered `write`) before the request is
  answered, so a **process crash** (`kill -9`, OOM kill) loses nothing that was acknowledged.
  A **power loss or kernel crash** loses at most the last `--fsync-interval-ms` (100 ms) with
  the default policy, and nothing with `--fsync always`.

> **Deviation from the first brief:** the memory-mapped Boost.Interprocess file with a 1.2
> growth factor and 1 GiB initial size was replaced, at your request, by heap structures with
> snapshot + WAL (`optimize` keeps its role: compact, swap, replace the file).

## Limits and trade-offs

* **Hot and very short prefixes are answered approximately** (except a partial first word of
  one or two letters, which the hot-prefix table answers exactly; the numbers below are from
  before it existed). Top-N by frequency under a
  prefix means scanning that prefix's subtree; budgets (`--max-visited`,
  `--max-user-visited`, `--max-candidates`) bound the work and set `truncated`. For a partial
  last word only the 64 most frequent matching dictionary words are tried, **except** after
  complete words whose subtree is small: if the complete words start at most 2048 stored queries
  (`ScanLimits::exact_scan`) they are scanned whole, whatever the word being typed, and the answer
  is exact (`exact_scans` in `/v1/stats`).
  Measured with `qac_bench` (1M synthetic queries, GCC 13, 2 cores, one thread, prefixes cut at
  random positions so 1–2 letter prefixes are over-represented; real logs will differ):

  | | lookups/s | p50 | p95 | p99 | flagged `truncated` |
  |---|---|---|---|---|---|
  | `rank=frequency`, index only (`--cache 0`) | ≈2.3k | 31 µs | 2.9 ms | 5.7 ms | 36% |
  | `rank=avg_word_freq`, index only | ≈0.84k | 44 µs | 8.0 ms | 15.7 ms | 36% |
  | `rank=frequency`, result cache on (`--cache 10000`) | ≈26.7k | 10 µs | 185 µs | 326 µs | 35% |
  | `rank=avg_word_freq`, result cache on | ≈17.6k | 10 µs | 225 µs | 466 µs | 35% |

  Two threads double the throughput (shared read lock). The average ranking is about 2.7× slower
  per uncached lookup because every scanned entry needs its word list and one frequency read per
  word instead of a single stored number.

  **Where the time goes** (callgrind plus a per-shape driver): lookup cost is proportional to the
  number of trie entries scanned, about 80–100 ns each, and nearly all of it is lookups that have
  no complete word before the one being typed:

  | query shape | share of time | mean | entries scanned | flagged `truncated` |
  |---|---|---|---|---|
  | 1-letter partial first word | 40% | 6.9 ms | ≈87,000 | 100% |
  | 2-letter partial first word | 15% | 2.5 ms | ≈31,000 | 100% |
  | 3-letter partial first word | 9% | 1.3 ms | ≈12,800 | 57% |
  | 4+ letter partial first word | 20% | 1.1 ms | ≈11,300 | 14% |
  | one complete first word | 13% | 1.1 ms | ≈11,600 | 0% |
  | anything after a first word | 4% | 6–250 µs | under 11,300 | 0–100% |

  Inside a scan the time splits roughly as: hat-trie bucket iteration 27%, moving between trie
  nodes (binary search in the children map) 25%, top-N selection and hit construction 16%,
  key-prefix comparison 8%; the dictionary scan for a partial word is only about 3–7%. So the fix
  is to scan less, not to tune the scan: that is what the hot-prefix table does for the first
  two rows of the table above (see *Hot-prefix table*); the other shapes are still scanned. The
  result cache already absorbs the repeated head prefixes. The scan cost grows with the data: at
  hundreds of millions of queries a head word holds millions of entries, so the default budget
  (1M entries, tens of ms) will be reached for them.

* Stored queries are limited to 32 words, 64 letters per word, 1024 bytes (configurable in
  `Limits`). A lookup is not refused for being longer; only its end is used (see *Long inputs*).
* JamSpell is not guaranteed thread-safe by contract; the test-suite checks that concurrent
  `FixFragment` calls are consistent (8 threads), nothing more.
* The server speaks plain HTTP; put TLS and authentication in a reverse proxy. The
  maintenance endpoints can be disabled with `--no-admin`.

## Tests and tools

```sh
ctest --test-dir build -j2        # 280+ tests: index (with brute-force oracles), hot-prefix table, tail fallback, text, WAL, snapshots, engine (fork and
                                  # inline modes, crash, concurrency), train, REST, HTTP, JamSpell
build/qac_bench --queries 1000000 # synthetic benchmark: training, lookups on 1/2/4 threads
```

The suite also passes under AddressSanitizer + UBSan + LeakSanitizer and ThreadSanitizer.
The JamSpell tests train a small model once at build time (≈250 MB RAM: the fork would reserve
≈4 GB for its default 100 M n-grams, so the build lowers that with the fork's `SPLL_MAX_GRAMS_SIZE` /
`SPLL_MAX_DICT_SIZE`) and skip themselves if `ru_RU.UTF-8` is missing.

## Layout

```
include/qac, src/     core: alphabet, text, index, wal, snapshot, engine, train, api, http_server
src/main.cpp          the qac command
cmake/jamspell/       build shim for the JamSpell fork (see the comment inside)
web/index.html        demo page, compiled into the binary
data/                 alphabet.txt, sample_queries.txt
docs/                 PROPOSALS.md: what became of the proposals, and what is still open
tests/, bench/        GoogleTest suite and benchmark
nix/, flake.nix       package, NixOS module, dev shell
third_party/          one submodule, jamspell, with hat-trie, array-hash, cereal, robin-map nested in it
```

JamSpell and qac are built from the same copy of hat-trie, array-hash and cereal (see
*Build*), so there is nothing to keep apart. The JamSpell headers are large, though, and the only
qac file that includes them (`src/jamspell_fixer.cpp`) includes nothing else from this project.
