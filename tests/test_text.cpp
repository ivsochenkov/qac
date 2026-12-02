#include <gtest/gtest.h>

#include <random>
#include <set>
#include <string>

#include "qac/alphabet.hpp"
#include "qac/crc32c.hpp"
#include "qac/text.hpp"
#include "qac/utf8.hpp"

using namespace qac;

namespace {
const Alphabet& real_alphabet() {
  static const Alphabet a = Alphabet::load(std::string(QAC_DATA_DIR) + "/alphabet.txt");
  return a;
}
std::string enc(const Alphabet& a, const std::string& utf8) {
  std::u32string cps;
  EXPECT_TRUE(utf8::decode(utf8, cps));
  std::string out;
  EXPECT_TRUE(a.encode_word(cps, out)) << utf8;
  return out;
}
}  // namespace

TEST(Crc32c, KnownVectors) {
  EXPECT_EQ(crc32c("123456789", 9), 0xE3069283u);
  EXPECT_EQ(crc32c("", 0), 0u);
  const std::string a(1000, 'x');
  const std::string b(777, 'y');
  EXPECT_EQ(crc32c_extend(crc32c(a.data(), a.size()), b.data(), b.size()),
            crc32c((a + b).data(), a.size() + b.size()));
}

TEST(Utf8, RoundTrip) {
  const std::string s = "aЖß€😀";
  std::u32string cps;
  ASSERT_TRUE(utf8::decode(s, cps));
  EXPECT_EQ(cps.size(), 5u);
  EXPECT_EQ(utf8::encode(cps), s);
}

TEST(Utf8, RejectsMalformed) {
  std::u32string out;
  EXPECT_FALSE(utf8::decode(std::string("\xC0\x80"), out));       // overlong NUL
  EXPECT_FALSE(utf8::decode(std::string("\xED\xA0\x80"), out));   // surrogate
  EXPECT_FALSE(utf8::decode(std::string("\xE2\x82"), out));       // truncated
  EXPECT_FALSE(utf8::decode(std::string("\x80"), out));           // stray continuation
  EXPECT_FALSE(utf8::decode(std::string("\xF5\x80\x80\x80"), out));  // > U+10FFFF
  EXPECT_FALSE(utf8::decode(std::string("a\xFF" "b"), out));
  EXPECT_TRUE(utf8::decode(std::string(), out));
}

TEST(Alphabet, ShippedFileLoads) {
  const Alphabet& a = real_alphabet();
  EXPECT_GT(a.size(), 80u);
  EXPECT_LE(a.size(), 255u);
}

TEST(Alphabet, CaseFolding) {
  const Alphabet& a = real_alphabet();
  EXPECT_EQ(enc(a, "Hello"), enc(a, "hELLO"));
  EXPECT_EQ(enc(a, "ПРИВЕТ"), enc(a, "привет"));
  EXPECT_EQ(enc(a, "STRASSE"), enc(a, "strasse"));
  EXPECT_EQ(enc(a, "Ñandú"), enc(a, "ñandú"));
  EXPECT_EQ(enc(a, "ÜBER"), enc(a, "über"));
  EXPECT_EQ(enc(a, "Été"), enc(a, "éTÉ"));
}

TEST(Alphabet, YoFoldsIntoYe) {
  const Alphabet& a = real_alphabet();
  EXPECT_EQ(enc(a, "ёж"), enc(a, "еж"));
  EXPECT_EQ(enc(a, "Ёлка"), enc(a, "елка"));
}

TEST(Alphabet, AccentsStayDistinct) {
  const Alphabet& a = real_alphabet();
  EXPECT_NE(enc(a, "uber"), enc(a, "über"));
  EXPECT_NE(enc(a, "cafe"), enc(a, "café"));
}

TEST(Alphabet, DecodeUsesCanonicalLowercase) {
  const Alphabet& a = real_alphabet();
  EXPECT_EQ(a.decode_word(enc(a, "ПриВет")), "привет");
  EXPECT_EQ(a.decode_word(enc(a, "Ёж")), "ее" == std::string("ее") ? "еж" : "");  // ё -> е
  EXPECT_EQ(a.decode_word(enc(a, "Don’t")), "don't");
  EXPECT_EQ(a.decode_word(enc(a, "ẞ")), "ß");
}

TEST(Alphabet, DigitsAreLetters) {
  const Alphabet& a = real_alphabet();
  EXPECT_NE(a.code(U'7'), 0);
  EXPECT_NE(enc(a, "iphone15"), "");
}

TEST(Alphabet, ForeignCharactersAreRejected) {
  const Alphabet& a = real_alphabet();
  std::string out;
  EXPECT_FALSE(a.encode_word(U"日本", out));
  EXPECT_FALSE(a.encode_word(U"a😀b", out));
  EXPECT_TRUE(out.empty());
}

TEST(Alphabet, FingerprintIsStableAndSensitive) {
  const auto a1 = Alphabet::from_string("a A\nb B\n");
  const auto a2 = Alphabet::from_string("a A\nb B\n");
  const auto a3 = Alphabet::from_string("a A\nb B\nc C\n");
  const auto a4 = Alphabet::from_string("a A\nb B\n@separators .\n");
  const auto a5 = Alphabet::from_string("b B\na A\n");  // different codes
  EXPECT_EQ(a1.fingerprint(), a2.fingerprint());
  EXPECT_NE(a1.fingerprint(), a3.fingerprint());
  EXPECT_NE(a1.fingerprint(), a4.fingerprint());
  EXPECT_NE(a1.fingerprint(), a5.fingerprint());
}

TEST(Alphabet, FormatErrors) {
  EXPECT_THROW(Alphabet::from_string(""), std::runtime_error);
  EXPECT_THROW(Alphabet::from_string("# only a comment\n"), std::runtime_error);
  EXPECT_THROW(Alphabet::from_string("a A\nA B\n"), std::runtime_error);     // A twice
  EXPECT_THROW(Alphabet::from_string("ab\n"), std::runtime_error);           // two chars
  EXPECT_THROW(Alphabet::from_string("a A\n@separators a\n"), std::runtime_error);
  EXPECT_THROW(Alphabet::from_string("a A\n@bogus x\n"), std::runtime_error);
  EXPECT_THROW(Alphabet::from_string("a U+ZZZ\n"), std::runtime_error);
  EXPECT_THROW(Alphabet::from_string("a U+D800\n"), std::runtime_error);     // surrogate
  EXPECT_THROW(Alphabet::from_string("a U+0020\n"), std::runtime_error);     // whitespace
  EXPECT_THROW(Alphabet::from_string("a \xFF\n"), std::runtime_error);       // bad UTF-8
}

TEST(Alphabet, ErrorMessagesNameTheLine) {
  try {
    Alphabet::from_string("a A\nb B\nab\n", "my.txt");
    FAIL();
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("my.txt:3"), std::string::npos) << e.what();
  }
}

TEST(Alphabet, LimitOf255Letters) {
  std::string text;
  for (int i = 0; i < 255; ++i) {
    std::string ch;
    utf8::append(static_cast<char32_t>(0x4E00 + i), ch);
    text += ch + "\n";
  }
  EXPECT_EQ(Alphabet::from_string(text).size(), 255u);
  std::string ch;
  utf8::append(static_cast<char32_t>(0x4E00 + 255), ch);
  EXPECT_THROW(Alphabet::from_string(text + ch + "\n"), std::runtime_error);
}

TEST(Alphabet, CommentsAndBom) {
  const auto a = Alphabet::from_string("\xEF\xBB\xBF# header\na A  # trailing\n\n  b B\r\n");
  EXPECT_EQ(a.size(), 2u);
}

// ------------------------------------------------------------------ TextProcessor

class TextTest : public ::testing::Test {
 protected:
  TextProcessor tp{real_alphabet()};
  std::vector<std::string> words;
  std::string partial;
  std::string detail;

  std::string shown() const { return tp.render(words); }
};

TEST_F(TextTest, SplitsAndNormalizes) {
  ASSERT_EQ(tp.parse_query("  New   York,\tWEATHER!  ", words), ParseError::None);
  EXPECT_EQ(shown(), "new york weather");
}

TEST_F(TextTest, MultilingualQuery) {
  ASSERT_EQ(tp.parse_query("Привет, мир! Straße ñandú", words), ParseError::None);
  EXPECT_EQ(shown(), "привет мир straße ñandú");
}

TEST_F(TextTest, PunctuationSeparatesButApostropheDoesNot) {
  ASSERT_EQ(tp.parse_query("don't e-mail (home)", words), ParseError::None);
  EXPECT_EQ(shown(), "don't e mail home");
}

TEST_F(TextTest, EmptyAndSeparatorOnlyQueriesAreRejectedForStorage) {
  EXPECT_EQ(tp.parse_query("", words), ParseError::Empty);
  EXPECT_EQ(tp.parse_query("   \t ", words), ParseError::Empty);
  EXPECT_EQ(tp.parse_query("...!!!", words), ParseError::Empty);
}

TEST_F(TextTest, UnknownCharacterRejectsWholeQuery) {
  EXPECT_EQ(tp.parse_query("good 日本語 query", words, &detail), ParseError::UnknownCharacter);
  EXPECT_TRUE(words.empty());
  EXPECT_NE(detail.find("日"), std::string::npos) << detail;
  EXPECT_EQ(tp.parse_query("emoji 😀", words), ParseError::UnknownCharacter);
}

TEST_F(TextTest, InvalidUtf8) {
  EXPECT_EQ(tp.parse_query(std::string("ab\xFF" "cd"), words), ParseError::InvalidUtf8);
}

TEST_F(TextTest, Limits) {
  Limits lim;
  lim.max_words = 3;
  lim.max_word_letters = 5;
  lim.max_input_bytes = 40;
  TextProcessor small(real_alphabet(), lim);
  EXPECT_EQ(small.parse_query("one two three", words), ParseError::None);
  EXPECT_EQ(small.parse_query("one two three four", words), ParseError::TooManyWords);
  EXPECT_EQ(small.parse_query("abcdef", words), ParseError::TooLong);
  EXPECT_EQ(small.parse_query(std::string(41, 'a'), words), ParseError::TooLong);
}

TEST_F(TextTest, PrefixWithPartialWord) {
  ASSERT_EQ(tp.parse_prefix("New Yo", words, partial), ParseError::None);
  EXPECT_EQ(shown(), "new");
  EXPECT_EQ(tp.alphabet().decode_word(partial), "yo");
}

TEST_F(TextTest, PrefixWithTrailingSpaceHasNoPartial) {
  ASSERT_EQ(tp.parse_prefix("new york ", words, partial), ParseError::None);
  EXPECT_EQ(shown(), "new york");
  EXPECT_TRUE(partial.empty());
  ASSERT_EQ(tp.parse_prefix("new york,", words, partial), ParseError::None);  // separator counts too
  EXPECT_TRUE(partial.empty());
  EXPECT_EQ(words.size(), 2u);
}

TEST_F(TextTest, PrefixSingleWordIsPartial) {
  ASSERT_EQ(tp.parse_prefix("hel", words, partial), ParseError::None);
  EXPECT_TRUE(words.empty());
  EXPECT_EQ(tp.alphabet().decode_word(partial), "hel");
}

TEST_F(TextTest, PrefixEmptyIsValid) {
  ASSERT_EQ(tp.parse_prefix("", words, partial), ParseError::None);
  EXPECT_TRUE(words.empty());
  EXPECT_TRUE(partial.empty());
  ASSERT_EQ(tp.parse_prefix("   ", words, partial), ParseError::None);
  EXPECT_TRUE(words.empty());
}

TEST_F(TextTest, PrefixRejectsForeignCharacters) {
  EXPECT_EQ(tp.parse_prefix("new 日", words, partial), ParseError::UnknownCharacter);
  EXPECT_TRUE(words.empty());
}

// ================================================================== parse_typed

namespace {
std::vector<std::string> enc_all(const Alphabet& a, std::initializer_list<const char*> words) {
  std::vector<std::string> out;
  for (const char* w : words) out.push_back(enc(a, w));
  return out;
}
}  // namespace

TEST(ParseTyped, BehavesLikeParsePrefixOnNormalInput) {
  const TextProcessor tp(real_alphabet());
  for (const char* typed : {"", "   ", "new york", "new york ", "NEW, YORK!", "a", "a ", "привет мир"}) {
    std::vector<std::string> w1, w2;
    std::string p1, p2;
    bool cut = true;
    ASSERT_EQ(tp.parse_prefix(typed, w1, p1), ParseError::None) << typed;
    ASSERT_EQ(tp.parse_typed(typed, w2, p2, cut), ParseError::None) << typed;
    EXPECT_EQ(w1, w2) << typed;
    EXPECT_EQ(p1, p2) << typed;
    EXPECT_FALSE(cut) << typed;
  }
}

TEST(ParseTyped, KeepsOnlyTheLastMaxWordsWords) {
  Limits l;
  l.max_words = 3;
  const TextProcessor tp(real_alphabet(), l);
  const Alphabet& a = real_alphabet();

  std::vector<std::string> words;
  std::string partial, detail;
  bool cut = false;
  ASSERT_EQ(tp.parse_typed("one two three four five ", words, partial, cut), ParseError::None);
  EXPECT_EQ(words, enc_all(a, {"three", "four", "five"}));
  EXPECT_TRUE(partial.empty());
  EXPECT_TRUE(cut);

  ASSERT_EQ(tp.parse_typed("one two three four five", words, partial, cut), ParseError::None);
  EXPECT_EQ(words, enc_all(a, {"three", "four"}));
  EXPECT_EQ(partial, enc(a, "five"));  // the word being typed is still the last token
  EXPECT_TRUE(cut);

  // exactly at the limit nothing is dropped
  ASSERT_EQ(tp.parse_typed("one two three ", words, partial, cut), ParseError::None);
  EXPECT_EQ(words.size(), 3u);
  EXPECT_FALSE(cut);

  // parse_prefix, used for everything that is stored, stays strict
  EXPECT_EQ(tp.parse_prefix("one two three four five ", words, partial), ParseError::TooManyWords);
}

TEST(ParseTyped, CutsOverLongInputAtACharacterBoundary) {
  Limits l;
  l.max_input_bytes = 24;
  const Alphabet& a = real_alphabet();
  // 52 bytes of 2-byte letters; the cut lands on, or inside, the second "привет"
  const std::string typed = "привет мир привет мир привет";
  ASSERT_EQ(typed.size(), 52u);
  for (std::size_t limit : {24u, 23u, 22u}) {
    l.max_input_bytes = limit;
    const TextProcessor tp(a, l);
    std::vector<std::string> words;
    std::string partial;
    bool cut = false;
    ASSERT_EQ(tp.parse_typed(typed, words, partial, cut), ParseError::None) << limit;
    // the first token of the cut text is a fragment ("ет", "т"...) and is dropped
    EXPECT_EQ(words, enc_all(a, {"мир"})) << limit;
    EXPECT_EQ(partial, enc(a, "привет")) << limit;
    EXPECT_TRUE(cut) << limit;
  }
  // the strict parser refuses the same text
  const TextProcessor strict(a, l);
  std::vector<std::string> words;
  std::string partial;
  EXPECT_EQ(strict.parse_prefix(typed, words, partial), ParseError::TooLong);
}

TEST(ParseTyped, DoesNotValidateWhatItDrops) {
  Limits l;
  l.max_words = 2;
  const TextProcessor tp(real_alphabet(), l);
  std::vector<std::string> words;
  std::string partial, detail;
  bool cut = false;
  // 日本 is outside the alphabet, but it falls off the front
  ASSERT_EQ(tp.parse_typed("日本 abc def ", words, partial, cut), ParseError::None);
  EXPECT_EQ(words.size(), 2u);
  EXPECT_TRUE(cut);
  // the same characters in the part that is kept are still an error
  EXPECT_EQ(tp.parse_typed("abc def 日本 ", words, partial, cut, &detail), ParseError::UnknownCharacter);
  EXPECT_TRUE(words.empty());
  EXPECT_NE(detail.find("日"), std::string::npos);
}

TEST(ParseTyped, StillRejectsWhatCannotBeAWord) {
  Limits l;
  l.max_word_letters = 5;
  const TextProcessor tp(real_alphabet(), l);
  std::vector<std::string> words;
  std::string partial;
  bool cut = false;
  EXPECT_EQ(tp.parse_typed("ab abcdefgh ", words, partial, cut), ParseError::TooLong);
  EXPECT_EQ(tp.parse_typed("\xFF\xFE", words, partial, cut), ParseError::InvalidUtf8);
  // one giant token is a word that is too long, however the input is cut
  Limits l2;
  l2.max_input_bytes = 16;
  l2.max_word_letters = 8;  // what is left after the cut (16 letters) is still too long
  const TextProcessor tp2(real_alphabet(), l2);
  EXPECT_EQ(tp2.parse_typed(std::string(100, 'a'), words, partial, cut), ParseError::TooLong);
}

// ================================================================== ParsedText (zero-copy tokenizer)

namespace {

// What a parse must give, worked out the slow way: decode, cut the code points at separators,
// check and encode word by word in order.
struct Reference {
  ParseError error = ParseError::None;
  std::vector<std::string> words;
  std::string partial;
};

Reference reference_parse(const Alphabet& a, const Limits& lim, const std::string& utf8, bool query) {
  Reference r;
  if (utf8.size() > lim.max_input_bytes) {
    r.error = ParseError::TooLong;
    return r;
  }
  std::u32string text;
  if (!utf8::decode(utf8, text)) {
    r.error = ParseError::InvalidUtf8;
    return r;
  }
  std::vector<std::u32string> tokens(1);
  for (char32_t cp : text) {
    if (a.is_separator(cp)) {
      if (!tokens.back().empty()) tokens.emplace_back();
    } else {
      tokens.back().push_back(cp);
    }
  }
  if (tokens.back().empty()) tokens.pop_back();
  const bool ends_with_separator = text.empty() || a.is_separator(text.back());
  for (const auto& tok : tokens) {
    if (tok.size() > lim.max_word_letters) {
      r.error = ParseError::TooLong;
      r.words.clear();
      return r;
    }
    std::string encoded;
    if (!a.encode_word(tok, encoded)) {
      r.error = ParseError::UnknownCharacter;
      r.words.clear();
      return r;
    }
    r.words.push_back(encoded);
    if (r.words.size() > lim.max_words) {
      r.error = ParseError::TooManyWords;
      r.words.clear();
      return r;
    }
  }
  if (query) {
    if (r.words.empty()) r.error = ParseError::Empty;
  } else if (!ends_with_separator && !r.words.empty()) {
    r.partial = r.words.back();
    r.words.pop_back();
  }
  return r;
}

std::string random_text(std::mt19937& rng) {
  static const std::vector<std::string> pieces = {"a", "b", "Z", "é", "ß", "и", "п", "7", " ", " ", "  ", ",", "-", "!",
                                                  "\t", "日", "\xC3", "ab", "word", "привет", "…", "."};
  std::string s;
  const std::size_t n = rng() % 14;
  for (std::size_t i = 0; i < n; ++i) s += pieces[rng() % pieces.size()];
  return s;
}

}  // namespace

TEST(ParsedText, AgreesWithAWordByWordReferenceOnRandomText) {
  const Alphabet& a = real_alphabet();
  Limits lim;
  lim.max_words = 4;
  lim.max_word_letters = 6;
  lim.max_input_bytes = 40;
  const TextProcessor tp(a, lim);
  std::mt19937 rng(42);
  ParsedText reused;  // one object for all of them: nothing may be left over from the one before
  unsigned ok = 0, errors = 0;
  for (int i = 0; i < 6000; ++i) {
    const std::string text = random_text(rng);
    for (const bool query : {true, false}) {
      const Reference want = reference_parse(a, lim, text, query);
      ParsedText fresh;
      const ParseError got_reused = query ? tp.parse_query(text, reused) : tp.parse_prefix(text, reused);
      const ParseError got_fresh = query ? tp.parse_query(text, fresh) : tp.parse_prefix(text, fresh);
      ASSERT_EQ(got_reused, want.error) << "'" << text << "' query=" << query;
      ASSERT_EQ(got_fresh, want.error);
      for (const ParsedText* p : {&reused, &fresh}) {
        ASSERT_EQ(std::vector<std::string>(p->words.begin(), p->words.end()), want.words) << "'" << text << "'";
        ASSERT_EQ(std::string(p->partial), want.partial) << "'" << text << "'";
      }
      (want.error == ParseError::None ? ok : errors) += 1;
    }
  }
  EXPECT_GT(ok, 3000u);
  EXPECT_GT(errors, 500u);  // the invalid ones must have been exercised, too
}

TEST(ParsedText, WordsAreViewsIntoItsOwnBufferAndSurviveUntilTheNextParse) {
  const TextProcessor tp(real_alphabet());
  ParsedText p;
  ASSERT_EQ(tp.parse_prefix("hello big wor", p), ParseError::None);
  ASSERT_EQ(p.words.size(), 2u);
  const std::string first(p.words[0]);
  EXPECT_EQ(first, enc(real_alphabet(), "hello"));
  EXPECT_EQ(std::string(p.partial), enc(real_alphabet(), "wor"));
  EXPECT_EQ(p.token_count(), 3u);
  EXPECT_EQ(p.starts, (std::vector<std::uint32_t>{0, 6, 10}));
  // the next parse replaces everything, a longer text included
  ASSERT_EQ(tp.parse_prefix("x ", p), ParseError::None);
  EXPECT_EQ(p.words.size(), 1u);
  EXPECT_TRUE(p.partial.empty());
  EXPECT_EQ(p.token_count(), 1u);
  EXPECT_EQ(p.starts, (std::vector<std::uint32_t>{0}));
  // a failed parse leaves nothing behind
  EXPECT_EQ(tp.parse_prefix("ok \xFF", p), ParseError::InvalidUtf8);
  EXPECT_TRUE(p.words.empty());
  EXPECT_TRUE(p.partial.empty());
}

TEST(ParsedText, StartsAreCodePointOffsetsIntoTheOriginalInput) {
  const Alphabet& a = real_alphabet();
  {
    ParsedText p;
    const TextProcessor tp(a);
    // multi-byte letters count as one each; separators and runs of spaces are skipped
    ASSERT_EQ(tp.parse_typed("привет  мир, hello wor", p), ParseError::None);
    EXPECT_EQ(p.starts, (std::vector<std::uint32_t>{0, 8, 13, 19}));
    EXPECT_FALSE(p.truncated);
  }
  {
    // the front is cut: the offsets still count from the start of what was typed
    Limits lim;
    lim.max_input_bytes = 12;
    const TextProcessor tp(a, lim);
    ParsedText p;
    ASSERT_EQ(tp.parse_typed("aaaa bbbb cccc dddd eeee", p), ParseError::None);
    EXPECT_TRUE(p.truncated);
    ASSERT_EQ(p.words.size(), 1u);
    EXPECT_EQ(std::string(p.words[0]), enc(a, "dddd"));  // "cc" is what is left of a cut word: dropped
    EXPECT_EQ(std::string(p.partial), enc(a, "eeee"));
    EXPECT_EQ(p.starts, (std::vector<std::uint32_t>{15, 20}));
  }
  {
    // too many words: the first ones are dropped, the offsets count from the start
    Limits lim;
    lim.max_words = 2;
    const TextProcessor tp(a, lim);
    ParsedText p;
    ASSERT_EQ(tp.parse_typed("one two  three four ", p), ParseError::None);
    EXPECT_TRUE(p.truncated);
    EXPECT_EQ(p.starts, (std::vector<std::uint32_t>{9, 15}));  // "three", "four"
  }
}

TEST(ParsedText, TheStrictParsersStillRefuseWhatTheyRefused) {
  Limits lim;
  lim.max_words = 2;
  const TextProcessor tp(real_alphabet(), lim);
  ParsedText p;
  EXPECT_EQ(tp.parse_query("a b c", p), ParseError::TooManyWords);
  EXPECT_TRUE(p.words.empty());
  EXPECT_EQ(tp.parse_query("   ", p), ParseError::Empty);
  EXPECT_EQ(tp.parse_query("日本", p), ParseError::UnknownCharacter);
  EXPECT_EQ(tp.parse_prefix("日本", p), ParseError::UnknownCharacter);
}

// ================================================================== Alphabet table

TEST(AlphabetTable, AgreesWithTheDefinitionForEveryCodePoint) {
  // letters: a/A, a Cyrillic one, and one beyond the table (U+1D400); separators: a BMP one
  // above the old small table (…), and two beyond it (U+1F600 and the line separator is space)
  const Alphabet a = Alphabet::from_string(
      "a A\nb B\nи И\nU+1D400 U+1D401\n@separators , . U+2026 U+1F600 U+3001\n");
  const std::set<char32_t> separators = {U',', U'.', 0x2026, 0x1F600, 0x3001};
  for (char32_t cp = 0; cp < 0x20000; ++cp) {
    const bool want_sep = Alphabet::is_space(cp) || separators.count(cp) != 0;
    ASSERT_EQ(a.is_separator(cp), want_sep) << std::hex << "U+" << static_cast<std::uint32_t>(cp);
    const bool letter = cp == U'a' || cp == U'A' || cp == U'b' || cp == U'B' || cp == 0x438 || cp == 0x418 ||
                        cp == 0x1D400 || cp == 0x1D401;
    ASSERT_EQ(a.code(cp) != 0, letter) << std::hex << "U+" << static_cast<std::uint32_t>(cp);
  }
  EXPECT_EQ(a.code(U'a'), a.code(U'A'));
  EXPECT_EQ(a.code(0x1D400), a.code(0x1D401));
  EXPECT_NE(a.code(U'a'), a.code(U'b'));
  EXPECT_FALSE(a.is_separator(U'a'));
  // a letter beyond the table is a letter, a separator beyond it a separator
  ParsedText p;
  const TextProcessor tp(a);
  std::string text = "ab";
  utf8::append(0x1D400, text);
  text += ",";
  utf8::append(0x1F600, text);
  text += "ba";
  ASSERT_EQ(tp.parse_prefix(text, p), ParseError::None);
  EXPECT_EQ(p.words.size(), 1u);
  EXPECT_EQ(p.words[0].size(), 3u);
  EXPECT_EQ(std::string(p.partial).size(), 2u);
}

// ================================================================== CRC32C

namespace {
// The definition, bit by bit (reflected Castagnoli polynomial).
std::uint32_t crc32c_bitwise(std::uint32_t crc, const unsigned char* p, std::size_t n) {
  crc = ~crc;
  while (n--) {
    crc ^= *p++;
    for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
  }
  return ~crc;
}
}  // namespace

TEST(Crc32c, MatchesTheBitwiseDefinitionForAnyLengthAndAlignment) {
  // whichever implementation crc32c_extend picked on this machine (the hardware instruction or
  // the tables): the known value for "123456789", then random data
  const std::string check = "123456789";
  EXPECT_EQ(crc32c_extend(0, check.data(), check.size()), 0xE3069283u);
  std::mt19937 rng(5);
  std::string data(600, '\0');
  for (auto& c : data) c = static_cast<char>(rng());
  for (std::size_t offset = 0; offset < 9; ++offset) {
    for (std::size_t len : {0u, 1u, 7u, 8u, 9u, 15u, 16u, 17u, 63u, 64u, 65u, 255u, 500u}) {
      const auto* p = reinterpret_cast<const unsigned char*>(data.data()) + offset;
      ASSERT_EQ(crc32c_extend(0, p, len), crc32c_bitwise(0, p, len)) << offset << "+" << len;
    }
  }
  // extending in pieces is the same as doing it at once
  std::uint32_t crc = 0;
  for (std::size_t i = 0; i < data.size(); i += 37) crc = crc32c_extend(crc, data.data() + i, std::min<std::size_t>(37, data.size() - i));
  EXPECT_EQ(crc, crc32c_bitwise(0, reinterpret_cast<const unsigned char*>(data.data()), data.size()));
}
