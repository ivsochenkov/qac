// Query text -> alphabet-encoded words, using Boost.Tokenizer without copying strings.
//
// The approach is the one of TTokenizer in the JamSpell fork: the token type handed to
// Boost.Tokenizer is a string view into the decoded text, so tokenizing makes no strings. The
// results of a parse live in a ParsedText, which keeps its buffers between parses: parsing
// many texts with one ParsedText allocates nothing once its buffers have grown to the size of
// the longest text.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "qac/alphabet.hpp"
#include "qac/common.hpp"

namespace qac {

enum class ParseError {
  None,
  Empty,             // add: no tokens at all
  InvalidUtf8,
  UnknownCharacter,  // a character outside the alphabet and the separators
  TooLong,           // input / word too long
  TooManyWords,
};

const char* to_string(ParseError e);

// The result of a parse, and the storage behind it. Not copyable or movable: `words` and
// `partial` are views into the object's own buffer, and they stay valid until the next parse
// with the same object.
class ParsedText {
 public:
  ParsedText() = default;
  ParsedText(const ParsedText&) = delete;
  ParsedText& operator=(const ParsedText&) = delete;

  std::vector<std::string_view> words;  // complete words, alphabet-encoded
  std::string_view partial;             // the word being typed, empty if none (parse_prefix / parse_typed)
  bool truncated = false;               // parse_typed: the front of the input was not used

  // Where every token (the complete words, then the partial word) starts, counted in code
  // points from the start of the ORIGINAL input, also when its front was cut off.
  std::vector<std::uint32_t> starts;

  // Number of tokens: the complete words plus the one being typed.
  std::size_t token_count() const noexcept { return words.size() + (partial.empty() ? 0 : 1); }

 private:
  friend class TextProcessor;
  struct Span {
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
  };
  std::u32string text_;       // the decoded input
  std::string arena_;         // the encoded words, one after the other
  std::vector<Span> tokens_;  // tokens of text_
  std::vector<Span> spans_;   // encoded words in arena_
};

class TextProcessor {
 public:
  explicit TextProcessor(const Alphabet& alphabet, Limits limits = {})
      : alphabet_(&alphabet), limits_(limits) {}

  const Alphabet& alphabet() const noexcept { return *alphabet_; }
  const Limits& limits() const noexcept { return limits_; }

  // A query to be stored: every token is a complete word. `out.words` receives the
  // alphabet-encoded tokens. Malformed queries are rejected as a whole.
  ParseError parse_query(std::string_view utf8, ParsedText& out, std::string* detail = nullptr) const;

  // Text typed so far. If it does not end with a separator, the last token is still being
  // typed and is returned in `out.partial` instead of `out.words`. Empty / separator-only
  // text is valid and yields nothing.
  ParseError parse_prefix(std::string_view utf8, ParsedText& out, std::string* detail = nullptr) const;

  // Like parse_prefix, but for text typed into a search box, where length is no reason to
  // refuse a request: only the END of the input is examined. If it is longer than
  // limits.max_input_bytes the front is cut off (at a character boundary, and the word that
  // may have been cut in half goes with it); if it then has more than limits.max_words
  // tokens, the first ones are dropped. `out.truncated` tells whether anything was dropped.
  // What is dropped is not validated; what is kept is checked as in parse_prefix (invalid
  // UTF-8, a character outside the alphabet, a word longer than max_word_letters).
  ParseError parse_typed(std::string_view utf8, ParsedText& out, std::string* detail = nullptr) const;

  // The same with owned strings, for code that is not on a hot path.
  ParseError parse_query(std::string_view utf8, std::vector<std::string>& words,
                         std::string* detail = nullptr) const;
  ParseError parse_prefix(std::string_view utf8, std::vector<std::string>& complete,
                          std::string& partial, std::string* detail = nullptr) const;
  ParseError parse_typed(std::string_view utf8, std::vector<std::string>& complete,
                         std::string& partial, bool& truncated,
                         std::string* detail = nullptr) const;

  // Encoded words -> UTF-8 text joined by single spaces.
  std::string render(const std::vector<std::string>& words) const;
  std::string render(const std::vector<std::string_view>& words) const;

 private:
  enum class Mode { Query, Prefix, Typed };
  ParseError parse(std::string_view utf8, Mode mode, ParsedText& out, std::string* detail) const;

  const Alphabet* alphabet_;
  Limits limits_;
};

}  // namespace qac
