# Proposals

The eight proposals of the previous version of this file are implemented; what they turned
into, what was measured, and where reality differed from what was written there, comes first.
What is still open follows. Numbers are from `qac_bench` (synthetic queries, one core) unless
said otherwise; see `README.md` for the tables and `CHANGES.md` for the list of changes.

## What became of the earlier proposals

| # | proposal | status |
|---|---|---|
| 1 | match the tail anywhere in a query | **done**, as a positional inverted index (`infix=1`) |
| 2 | trigger threshold for the fallback | **done**: `tail_below` |
| 3 | exact lookups after a complete word | **done**: a subtree of up to 2048 stored queries is scanned whole |
| 3b | hot lists for other expensive shapes | **done for one complete first word**: `--hot-head-words`; 3 and more letters, and two-word prefixes, are not |
| 4 | `rank=avg_word_freq` for hot lists | **done**, approximate unless a list is the whole set (then `truncated` is false) |
| 5 | typo tolerance for the word being typed | **done** as a rescue: one letter, only if nothing was found |
| 6 | tell the client where the match starts | **done**: `matched_from` (code points) and `completion` |
| 7 | observability of the fallback | **done**: `tail_requests`, `tail_rescued`, `infix_requests`, `fuzzy_requests`, `no_result`, `exact_scans` |
| 8 | alternative merge across lookups | **done**: `merge=score` |

**Corrections to what proposal 1 said.** It estimated that indexing every word suffix of a query
would cost "roughly 3-4x for the query trie" and suggested windows of at most three words would
help. Measured on 1M queries of 3.5 words (allocator-measured, keys made unique by appending the
query id, which my first experiment forgot): suffixes, windows of three words and windows of two
words all cost 126-131 MiB on top of the 70 MiB query trie, about 2.8x in total. The cost is the
number of entries (2.5M), not their length, so windows do not save memory. The inverted index costs
about 17-22 bytes per query (+25-30%), which is why it was chosen.

**A hypothesis that did not hold.** Profiling training showed 71% of the instructions inside the
query trie's insert, and the isolated microbenchmark showed `std_map_children` inserting 2.2x
faster than `flat_map_children` (0.64 s vs 1.43 s per million). In the real insertion path the
difference was 3% (2.74 s vs 2.83 s best of four), and lookups were 5% slower, so no option was
added. The time goes to the hash-and-descend work of the trie itself, not to moving children.

## Open

### 1. Make training faster again: where the time is now

Per million lines (3.5 words each, one core): reading 0.04 s, tokenizing and encoding 0.21 s
(no heap allocation at all any more), inserting into the index about 2.35 s, writing the snapshot
about 0.3 s. So 85% is the insertion, and it is the data structure. Ideas, none tried:
* **Overlap the stages.** A thread that reads and tokenizes into batches while another inserts
  would hide the 0.25 s of tokenizing (about 8%) and is the only pipeline-shaped saving there is.
* **Insert in an order that suits the trie.** Sorting a batch of keys before inserting makes the
  descents share their path. It needs the keys in memory (a batch, not the whole file), and it
  changes the order of ids, which the snapshot does not care about but the tie order of equal
  frequencies does ("older id first").
* **Shard and merge.** Build several indexes from slices of the file and merge them; the merge of two
  tries is a walk of both. The most promising for a many-core machine, and the largest change.

### 2. The inverted index

* **Smaller postings.** Lists sorted by query id compress to about 1-2 bytes per posting with
  delta + varint coding and a position nibble, 2-3x smaller than the 5 bytes now. Lookups would
  decode instead of index; worth it only if the pool is large enough for the 22 bytes per query to
  hurt.
* **The user's history** is not searched inside queries. Its trie is small, so scanning the user's
  entries for the phrase (as `top_user` already does for the start) would be enough.
* **A lone word being typed** has no anchor word, so no inside match; an inverted index over word
  prefixes (or the candidate words of the partial, as `top_global` does) could serve `min_tail=1`.
* **Bag of words.** The index can answer "contains all of these words, in any order" by
  intersecting the lists of the rarest words; the phrase check is then just dropped. Whether that is
  wanted in an autocomplete (as opposed to a search box) is a product question.
* **Rare words first.** The scan reads the list of the rarest word of the phrase. For `of the` both
  lists are huge and the budget cuts the scan; a posting list ordered by the query's frequency
  (rebuilt periodically, as a hot list is) would let such a scan stop early.

### 3. Typo rescue

It costs up to 2000 dictionary probes (about 0.3 ms) and only runs when nothing was found, but it
treats every letter equally. A keyboard-aware cost (neighbouring keys), the ranking of fuzzy matches
by frequency *and* by how close the form is, and two-error forms for long words would make it
better; it also does not touch the complete words before the last one (that is `correct=1`).

### 4. Hot lists

The heads cover one complete first word. The next shapes by cost are a complete first word plus one
or two letters of the second (`weather ne`), three-letter partial first words, and two-word prefixes.
The same exact-and-maintained construction works for all of them; the question is how many lists
the traffic justifies. `/v1/stats` has `hot_lookups` and `exact_scans` to see how much is answered
by them; counting the lookups that still scan, per shape, would say which list to add next.

### 5. Weights of `merge=score`

The score (frequency x matched share, halved for inside matches, quartered for fuzzy ones) is a
first guess. It should be fitted to click logs; the weights are three constants in
`Engine::complete`.

### 6. The log

A record is written with one `write(2)` and, with `--fsync always`, one `fsync` each. Under load,
group commit (several records, one `fsync`) would raise the write rate without weakening the
guarantee for the writes that waited. Compression of the records is not worth it: they are about
20-60 bytes.
