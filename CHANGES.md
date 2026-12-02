# Changes (3): zero-copy tokenizer, faster training, WAL rewrite, robin_map, inverted index, and the rest of the proposals

Built against the JamSpell fork at `edd24bb`. That revision fixes the array-hash include path, so
the workaround in `cmake/jamspell` and `docs/jamspell-fork-array-hash-include.patch` (change 2
below) are gone.

## What changed

* **Zero-copy tokenizer** (`include/qac/text.hpp`, `src/text.cpp`). The token type given to
  Boost.Tokenizer is a view into the decoded text, as in the fork's `TTokenizer`; a reusable
  `ParsedText` holds the decoded text, one arena of encoded words and the token records, so
  steady-state parsing allocates nothing. `TextProcessor::parse_query / parse_prefix /
  parse_typed(text, ParsedText&)` are the hot-path API (the `vector<std::string>` overloads
  remain, built on it, for code that is not on a hot path). `Alphabet` classifies a character
  with one table read (a 64K table of letter code + separator bit) instead of a branch chain and a
  binary search. `ParsedText::starts` gives the code-point offset of every token in the original
  input (used for `matched_from`).
* **Training.** Per 1M lines: ~3.2 s and 1.5M heap allocations (was 3.6-3.9 s, 5.1M): the loop
  reuses one `ParsedText`, `Index::add_global/add_user` reuse scratch vectors and descend the
  trie once per query (insert instead of find + insert), and CRC32C uses the SSE4.2 instruction
  where available (runtime-detected, same polynomial, tested against the bitwise definition).
  What the profile showed and what was not worth doing is in `docs/PROPOSALS.md`.
* **WAL rewrite** (`include/qac/wal.hpp`, `src/wal.cpp`). One struct per message
  (`wal::AddGlobal`, `AddUser`, `RemoveGlobal`, `RemoveUser`) in a `std::variant`; a record is
  `WalRecord{seq, message}` and its payload a cereal `BinaryOutputArchive` (native-endian, not
  portable, words written with one-byte lengths). Segment format `QACWAL02`: the header gains a
  byte-order probe. Old `QACWAL01` logs are **rejected with a message that says what to do**
  (clean break, as decided).
* **`tsl::robin_map`** (from JamSpell's `third_party/robin-map`) holds the hot-prefix table
  instead of `std::unordered_map` (CMake target `qac_robin_map`).
* **Inverted index** (`Index::enable_infix_index`, `Index::top_infix`): a positional posting list
  per word (5 bytes per occurrence) and a frequency per query. Queries that *contain* the typed
  words after their first word are found, `infix=1` by default. About 22 bytes per query; derived
  data, built at start-up and by `optimize`. See the README.
* **The other proposals** (`docs/PROPOSALS.md` has the status of each): `tail_below`;
  exact scan of small subtrees after complete words (`ScanLimits::exact_scan`); hot lists of the
  first words (`--hot-head-words`) and answering `rank=avg_word_freq` from the hot lists; typo
  rescue (`Index::fuzzy_candidates`, `typo=1`); `matched_from` and `completion` on every
  suggestion; counters in `/v1/stats`; `merge=score`.
* **Interfaces.** `GET /v1/complete` takes `tail_below`, `infix`, `typo`, `merge`; suggestions
  have `matched_from` (always), `completion`, `infix`, `fuzzy` (when set). `qac serve` takes
  `--no-infix`, `--no-typo`, `--hot-head-words`; `qac complete` takes `--tail-below`, `--infix`,
  `--no-typo`, `--merge`. The demo page applies a suggestion with `matched_from` / `completion`
  and has controls for the new parameters. `qac_bench` has `--inside`, `--no-infix`, `--no-typo`,
  `--score`, `--hot-head-words`, `--exact-scan`.

## Things that behave differently from change 2

1. **Defaults.** Matches inside queries and the typo rescue are on: requests can return
   suggestions they did not before. `qac serve --no-infix --no-typo` (and `infix=0&typo=0` per
   request) give the earlier behaviour. `--no-infix` also builds no inverted index.
2. **The WAL format changed**, old logs are refused (see above). To upgrade: start the previous
   version, let it take a snapshot (`POST /v1/snapshot`, or stop it with `SIGTERM`), then start
   this one. Snapshots are unchanged.
3. **Some lookups are now exact that were approximate**: a partial word after complete words whose
   subtree is up to 2048 queries is scanned whole, so the answer can include queries the 64-word
   dictionary path would have missed (`exact_scans` counts them).
4. **`rank=avg_word_freq`** for a first word of 1-2 letters is answered from the hot lists:
   approximate (and `truncated`) unless a list holds the whole set.
5. **Memory and start-up.** The inverted index costs about 22 bytes per query and ~0.1 s per
   million queries at start-up; the head lists about 1.6 KiB each, 1000 of them.
6. **Code.** `WalRecord` has `seq` and `message` instead of an op and optional fields;
   `Engine::write_record` takes a `wal::Message`; `Index::ScanStats` has `exact`;
   `Index::Hit` has `from`; `Index::HotPrefixConfig` has `head_words`.
7. Clang was not tried (see the README).

## Tested

* 284 tests (it was 251). New: `tests/test_infix.cpp` (the inverted index against a model after
  long random write sequences, fuzzy candidates against a brute-force oracle, hot heads and
  average-rank lists, and the engine features), tokenizer tests against a word-by-word reference
  on random text, the alphabet table against its definition for every code point below U+20000,
  CRC32C against the bitwise definition, WAL format tests (old format, other byte order), and API
  tests. Mutation checks: breaking the phrase verification, the frequency bookkeeping of removals,
  and the maintenance of the head lists is each caught by a test.
* AddressSanitizer + UBSan + LeakSanitizer and ThreadSanitizer: clean on the 283 tests that existed when
  they were run, and on the 284th (the concurrent engine test, with every feature on) run on its own.
* End to end with the real binary: infix, tail, `matched_from` and typo rescue over HTTP; `kill -9` and
  recovery from the new WAL; the refusal of an old-format log (exit code 1 with the message).
* Benchmarks and what the profile showed: README and `docs/PROPOSALS.md`.

## Files (this change)

Changed: `CMakeLists.txt`, `README.md`, `bench/bench.cpp`, `cmake/jamspell/CMakeLists.txt`, `docs/PROPOSALS.md`, `include/qac/alphabet.hpp`, `include/qac/api.hpp`, `include/qac/engine.hpp`, `include/qac/index.hpp`, `include/qac/text.hpp`, `include/qac/wal.hpp`, `src/alphabet.cpp`, `src/api.cpp`, `src/crc32c.cpp`, `src/engine.cpp`, `src/index.cpp`, `src/main.cpp`, `src/text.cpp`, `src/train.cpp`, `src/wal.cpp`, `tests/CMakeLists.txt`, `tests/test_api.cpp`, `tests/test_engine.cpp`, `tests/test_hot.cpp`, `tests/test_index.cpp`, `tests/test_tail.cpp`, `tests/test_text.cpp`, `tests/test_wal.cpp`, `web/index.html` and this file.
Added: `tests/test_infix.cpp`.
Removed (delete them; a zip cannot carry that): `docs/jamspell-fork-array-hash-include.patch`.

---

# Changes (2): JamSpell master, always built, third-party code from JamSpell

## What changed

* **JamSpell `master`.** `third_party/jamspell` is the `master` branch of
  <https://github.com/ivsochenkov/JamSpell> (`.gitmodules`: `branch = master`; developed against
  commit `90b9483`). qac's wrapper (`jamspell_fixer.cpp`) and the test helper compile and pass
  against it unchanged.
* **Not optional.** The CMake option `QAC_WITH_JAMSPELL`, the `QAC_HAVE_JAMSPELL` `#ifdef`s and the
  Nix output `qac-no-jamspell` are gone; JamSpell is always built and linked, and its tests always
  run. `--jamspell-model` stays optional at run time: without a model `correct=1` answers `501`
  (`"spell correction is not configured"`), as before.
* **Third-party code comes from JamSpell.** The submodules `hat-trie`, `cereal` and `googletest` of
  qac are removed. hat-trie, array-hash, cereal and robin-map are taken from the submodules nested in
  `third_party/jamspell`, so JamSpell and qac are built from the same copy of each:

  ```
  third_party/jamspell
    third_party/hat-trie
      third_party/array-hash
        third_party/cereal
    third_party/robin-map
  ```

  CMake stops with the name of the missing file if a submodule is not checked out. This also made
  the old workaround unnecessary (JamSpell's targets were built with `tsl` renamed, because the
  old fork carried its own copy of those containers); it is removed.
* **googletest** is an installed package (`find_package(GTest)`, like the fork's own tests):
  `libgtest-dev` on Debian/Ubuntu, `gtest` in Nix.
* **The fork's build bug.** JamSpell `master` does not build from a fresh checkout: its
  `jamspell/CMakeLists.txt` adds `third_party/hat-trie/third_party/include` for array-hash, which
  does not exist (`tsl/array_map.h: No such file or directory`). `cmake/jamspell/CMakeLists.txt`
  works around it, so qac builds with the fork untouched. The fix for the fork was
  `docs/jamspell-fork-array-hash-include.patch`. *Superseded:* the fork's `edd24bb` contains the fix,
  and change 3 removed the workaround and the patch.
* **Test model training needs 250 MB instead of 4 GB.** The fork reserves memory for 100 million
  n-grams and a 5 million word dictionary however small the text is. The test build now sets the
  fork's own `SPLL_MAX_GRAMS_SIZE` / `SPLL_MAX_DICT_SIZE` (4 M / 200 k; the test text has 155 k
  n-grams), which are capacities and caps far above the data.
* **Nix** (`flake.nix`, `nix/package.nix`): the four inputs are replaced by one,
  `git+https://github.com/ivsochenkov/JamSpell?ref=master&submodules=1`; `gtest` comes from nixpkgs.
  **Not verified** (no Nix here); the repository has no `flake.lock`, run `nix flake lock`.

## Things to know

1. **hat-trie moves** from `f2eb2df` to the revision JamSpell `master` pins (`c56413d`; array-hash is
   now its own submodule under it). qac's index code compiled unchanged. Snapshots are compatible
   both ways: a snapshot written by a build with the old hat-trie loads in one with the new, and the
   other way round, with identical answers (checked with a driver built against both). The bytes of
   two snapshots of the same data are not identical, however, not even between two runs of the same
   binary (about 0.4% of the bytes differ; probably padding), so do not compare snapshot files
   byte for byte.
2. **Building now needs** the JamSpell submodule tree, Boost `locale`, an installed GoogleTest, and
   the `ru_RU.UTF-8` locale for the tests (they train a model).
3. **To follow the fork's master:**
   `git submodule update --init --remote third_party/jamspell && git submodule update --init --recursive`,
   then commit the new submodule revision.
4. Clang was not tried against the current master (see README, *Compilers*).

## Applying it to your repository

Rehearsed in a scratch repository with the old four-submodule layout (the order matters: `git rm`
refuses to run while `.gitmodules` has unstaged changes):

```sh
git apply qac-jamspell-master.patch     # may warn about whitespace inside the embedded fork patch
git add .gitmodules
git rm -f third_party/hat-trie third_party/cereal third_party/googletest
                                        # "Could not find section in .gitmodules" warnings are expected
rm -rf .git/modules/third_party/{hat-trie,cereal,googletest}      # optional clean-up
git submodule update --init --remote third_party/jamspell         # jamspell -> master
git submodule update --init --recursive
git add -A && git commit
```

The result is `third_party/jamspell` at `90b9483` with hat-trie `c56413d`, array-hash `47caff3`,
cereal `22a1b36` and robin-map `91362aa` nested in it, which is what this change was built and
tested against.

## Files (this change)

Changed: `CMakeLists.txt`, `cmake/jamspell/CMakeLists.txt`, `tests/CMakeLists.txt`, `.gitmodules`,
`src/main.cpp`, `include/qac/jamspell_fixer.hpp`, `flake.nix`, `nix/package.nix`, `README.md`,
`CHANGES.md`. New: `docs/jamspell-fork-array-hash-include.patch`.

---

# Changes (1): tail fallback, long inputs, hot-prefix table

## New behaviour

* **Tail fallback** (`tail`, `min_tail` request parameters; `qac serve --tail --min-tail` for the
  defaults; `qac complete --tail --min-tail`). A lookup that finds fewer than N global / M user
  suggestions is retried with the last `tail` words of the input (the word being typed counts),
  then one word fewer, down to `min_tail`. Defaults: 3 and 2. `tail=0` restores the old behaviour.
  Both lists fall back, independently. Details: README, *Long inputs: the tail fallback*.
* **`matched_words`** on every suggestion: how many trailing words of the input it matches.
* **Over-long input** to `/v1/complete` (more than 32 words or 1024 bytes) is no longer a `400`:
  only its end is used, and `input_truncated: true` is returned. Storing queries stays strict.
* **`correct=1`** corrects only the words a lookup can use (the last `tail` words). With
  `tail=0` it corrects all complete words as before.
* **Hot-prefix table** (`--hot-prefix-letters 2`, `--hot-prefix-top 100`): exact, precomputed top
  lists for a partial first word of 1-2 letters, kept current by writes. Details: README,
  *Hot-prefix table*. `/v1/stats` gains `hot_lookups`, `hot_prefixes`, `hot_entries`.
* **Dictionary scan skipped** when the complete words in front of a partial word start no stored
  query (one trie probe; same answers, much cheaper for the fallback's empty lookups).
* Demo page: `tail words` / `down to` fields; accepting a suggestion that matched only the last
  words replaces just those words, and shows a "last N words" label.
* `qac_bench`: `--hot-prefix-letters`, `--tail`, `--min-tail`, `--junk-words`, `--short-partials`;
  prints the share of lookups with no result.

## Things that behave differently from 0.1.0

1. **The fallback is on by default** (tail 3, min_tail 2): `/v1/complete` can now return
   suggestions for inputs that used to return nothing, and lists more than the plain lookup
   would for inputs with fewer than N matches. Start the server with `--tail 0` to keep the
   old behaviour server-wide.
2. A word the index has never seen no longer empties the result; it only disables the lookups
   that contain it.
3. The JSON of a suggestion has a new field (`matched_words`).
4. The server builds the hot-prefix table at start-up and after `optimize` (about 0.1 µs per
   query). `--hot-prefix-letters 0` switches it off. For 1-2 letter first words the answer is now
   exact where it used to be approximate (and `truncated` is false).
5. `Index::ScanStats` has two new fields (`scanned`, `hot`); `Index` has
   `enable_hot_prefixes()`; `TextProcessor` has `parse_typed()` (`parse_prefix` is unchanged).

## Files

Changed: `include/qac/{index,engine,api,text}.hpp`, `src/{index,engine,api,text,main}.cpp`,
`web/index.html`, `bench/bench.cpp`, `README.md`, `tests/{CMakeLists.txt,test_text.cpp,test_api.cpp}`.
New: `tests/test_hot.cpp`, `tests/test_tail.cpp`, `docs/PROPOSALS.md`, this file.
