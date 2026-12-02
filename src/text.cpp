#include "qac/text.hpp"

#include <boost/tokenizer.hpp>

#include "qac/utf8.hpp"

namespace qac {

const char* to_string(ParseError e) {
  switch (e) {
    case ParseError::None: return "none";
    case ParseError::Empty: return "empty query";
    case ParseError::InvalidUtf8: return "invalid UTF-8";
    case ParseError::UnknownCharacter: return "character outside the alphabet";
    case ParseError::TooLong: return "query or word too long";
    case ParseError::TooManyWords: return "too many words";
  }
  return "?";
}

namespace {

// What Boost.Tokenizer hands out: a view into the decoded text (compare TTokenizer::token_t in
// the JamSpell fork). assign() is the hook through which the tokenizer fills its token.
class TokenView : public std::u32string_view {
 public:
  void assign(const char32_t* b, const char32_t* e) noexcept {
    static_cast<std::u32string_view&>(*this) = std::u32string_view(b, static_cast<std::size_t>(e - b));
  }
};

// Boost.Tokenizer TokenizerFunction: splits on whitespace and the alphabet's separators.
class SeparatorFunc {
 public:
  explicit SeparatorFunc(const Alphabet* a = nullptr) : alphabet_(a) {}

  void reset() {}

  bool operator()(const char32_t*& next, const char32_t* end, TokenView& tok) const {
    while (next != end && alphabet_->is_separator(*next)) ++next;
    if (next == end) return false;
    const char32_t* begin = next;
    while (next != end && !alphabet_->is_separator(*next)) ++next;
    tok.assign(begin, next);
    return true;
  }

 private:
  const Alphabet* alphabet_;
};

using CodePointTokenizer = boost::tokenizer<SeparatorFunc, const char32_t*, TokenView>;

}  // namespace

ParseError TextProcessor::parse(std::string_view utf8, Mode mode, ParsedText& out,
                                std::string* detail) const {
  out.words.clear();
  out.partial = {};
  out.truncated = false;
  out.starts.clear();
  out.tokens_.clear();
  out.spans_.clear();
  out.arena_.clear();

  // Over-long input: a stored query is refused, a typed text is cut to its end, at the start of a
  // character so that what is kept is still valid UTF-8 if the input was.
  std::size_t cut_chars = 0;
  bool cut_bytes = false;
  if (utf8.size() > limits_.max_input_bytes) {
    if (mode != Mode::Typed) {
      if (detail) *detail = "input longer than " + std::to_string(limits_.max_input_bytes) + " bytes";
      return ParseError::TooLong;
    }
    std::size_t start = utf8.size() - limits_.max_input_bytes;
    while (start < utf8.size() && (static_cast<unsigned char>(utf8[start]) & 0xC0) == 0x80) ++start;
    for (std::size_t i = 0; i < start; ++i)
      if ((static_cast<unsigned char>(utf8[i]) & 0xC0) != 0x80) ++cut_chars;  // characters dropped
    utf8.remove_prefix(start);
    cut_bytes = true;
    out.truncated = true;
  }

  if (!utf8::decode(utf8, out.text_)) return ParseError::InvalidUtf8;
  const std::u32string& text = out.text_;
  if (text.empty()) return mode == Mode::Query ? ParseError::Empty : ParseError::None;
  const bool ends_with_separator = alphabet_->is_separator(text.back());

  // Tokens: views into the decoded text, noted as (offset, length).
  const char32_t* const base = text.data();
  const CodePointTokenizer tokenizer(base, base + text.size(), SeparatorFunc(alphabet_));
  for (const TokenView& tok : tokenizer)
    out.tokens_.push_back({static_cast<std::uint32_t>(tok.data() - base), static_cast<std::uint32_t>(tok.size())});

  std::size_t first = 0;  // the first token that is looked at
  if (mode == Mode::Typed) {
    // The first token of a cut text may be the end of a word that was cut in half.
    if (cut_bytes && out.tokens_.size() > 1) first = 1;
    if (out.tokens_.size() - first > limits_.max_words) {
      first = out.tokens_.size() - limits_.max_words;
      out.truncated = true;
    }
  }

  // Encode the words into one arena, in the order of the tokens (so that the first error is the
  // same one a word-by-word parse would report).
  out.arena_.reserve(text.size());
  for (std::size_t i = first; i < out.tokens_.size(); ++i) {
    const auto& tok = out.tokens_[i];
    if (tok.length > limits_.max_word_letters) {
      if (detail) *detail = "word longer than " + std::to_string(limits_.max_word_letters) + " letters";
      return ParseError::TooLong;
    }
    const auto offset = static_cast<std::uint32_t>(out.arena_.size());
    for (std::uint32_t k = 0; k < tok.length; ++k) {
      const char32_t cp = base[tok.offset + k];
      const unsigned char c = alphabet_->code(cp);
      if (c == 0) {
        if (detail) {
          std::string ch;
          utf8::append(cp, ch);
          *detail = "character '" + ch + "' is not in the alphabet";
        }
        return ParseError::UnknownCharacter;
      }
      out.arena_.push_back(static_cast<char>(c));
    }
    out.spans_.push_back({offset, tok.length});
    out.starts.push_back(static_cast<std::uint32_t>(cut_chars + tok.offset));
    if (mode != Mode::Typed && out.spans_.size() > limits_.max_words) {
      if (detail) *detail = "more than " + std::to_string(limits_.max_words) + " words";
      return ParseError::TooManyWords;
    }
  }

  // The arena does not grow any more: now the views can be taken.
  out.words.reserve(out.spans_.size());
  for (const auto& sp : out.spans_) out.words.emplace_back(out.arena_.data() + sp.offset, sp.length);
  if (mode != Mode::Query && !ends_with_separator && !out.words.empty()) {
    out.partial = out.words.back();
    out.words.pop_back();
  }
  if (mode == Mode::Query && out.words.empty()) return ParseError::Empty;
  return ParseError::None;
}

ParseError TextProcessor::parse_query(std::string_view utf8, ParsedText& out, std::string* detail) const {
  const ParseError e = parse(utf8, Mode::Query, out, detail);
  if (e != ParseError::None) out.words.clear();
  return e;
}

ParseError TextProcessor::parse_prefix(std::string_view utf8, ParsedText& out, std::string* detail) const {
  const ParseError e = parse(utf8, Mode::Prefix, out, detail);
  if (e != ParseError::None) {
    out.words.clear();
    out.partial = {};
  }
  return e;
}

ParseError TextProcessor::parse_typed(std::string_view utf8, ParsedText& out, std::string* detail) const {
  const ParseError e = parse(utf8, Mode::Typed, out, detail);
  if (e != ParseError::None) {
    out.words.clear();
    out.partial = {};
  }
  return e;
}

namespace {
void copy_words(const ParsedText& p, std::vector<std::string>& words) {
  words.assign(p.words.begin(), p.words.end());
}
}  // namespace

ParseError TextProcessor::parse_query(std::string_view utf8, std::vector<std::string>& words,
                                      std::string* detail) const {
  ParsedText p;
  const ParseError e = parse_query(utf8, p, detail);
  copy_words(p, words);
  return e;
}

ParseError TextProcessor::parse_prefix(std::string_view utf8, std::vector<std::string>& complete,
                                       std::string& partial, std::string* detail) const {
  ParsedText p;
  const ParseError e = parse_prefix(utf8, p, detail);
  copy_words(p, complete);
  partial.assign(p.partial);
  return e;
}

ParseError TextProcessor::parse_typed(std::string_view utf8, std::vector<std::string>& complete,
                                      std::string& partial, bool& truncated,
                                      std::string* detail) const {
  ParsedText p;
  const ParseError e = parse_typed(utf8, p, detail);
  copy_words(p, complete);
  partial.assign(p.partial);
  truncated = p.truncated;
  return e;
}

std::string TextProcessor::render(const std::vector<std::string>& words) const {
  std::string out;
  for (std::size_t i = 0; i < words.size(); ++i) {
    if (i) out.push_back(' ');
    out += alphabet_->decode_word(words[i]);
  }
  return out;
}

std::string TextProcessor::render(const std::vector<std::string_view>& words) const {
  std::string out;
  for (std::size_t i = 0; i < words.size(); ++i) {
    if (i) out.push_back(' ');
    out += alphabet_->decode_word(words[i]);
  }
  return out;
}

}  // namespace qac
