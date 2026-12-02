#include "qac/wal.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <istream>
#include <ostream>
#include <stdexcept>
#include <streambuf>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cereal/archives/binary.hpp>
#include <cereal/types/variant.hpp>

#include "qac/crc32c.hpp"

// How the messages are written. Found by argument-dependent lookup, hence in qac::wal. The
// words are written compactly (one byte for the count and for each length, which the limits
// guarantee to be enough) instead of with cereal's 8 byte sizes; every other field is plain.
namespace qac::wal {

template <class Archive>
void save_words(Archive& ar, const std::vector<std::string>& words) {
  if (words.size() > 255) throw std::length_error("WAL record with more than 255 words");
  ar(static_cast<std::uint8_t>(words.size()));
  for (const auto& w : words) {
    if (w.size() > 255) throw std::length_error("WAL record with a word of more than 255 letters");
    ar(static_cast<std::uint8_t>(w.size()));
    ar(cereal::binary_data(w.data(), w.size()));
  }
}

template <class Archive>
void load_words(Archive& ar, std::vector<std::string>& words) {
  std::uint8_t n = 0;
  ar(n);
  if (n == 0) throw cereal::Exception("WAL record without words");
  words.assign(n, {});
  for (auto& w : words) {
    std::uint8_t len = 0;
    ar(len);
    if (len == 0) throw cereal::Exception("WAL record with an empty word");
    w.resize(len);
    ar(cereal::binary_data(w.data(), len));
  }
}

template <class Archive>
void save(Archive& ar, const AddGlobal& m) {
  ar(m.count);
  save_words(ar, m.words);
}
template <class Archive>
void load(Archive& ar, AddGlobal& m) {
  ar(m.count);
  load_words(ar, m.words);
}

template <class Archive>
void save(Archive& ar, const AddUser& m) {
  ar(m.user, m.count, m.timestamp, static_cast<std::uint8_t>(m.also_global ? 1 : 0));
  save_words(ar, m.words);
}
template <class Archive>
void load(Archive& ar, AddUser& m) {
  std::uint8_t also = 0;
  ar(m.user, m.count, m.timestamp, also);
  m.also_global = also != 0;
  load_words(ar, m.words);
}

template <class Archive>
void serialize(Archive& ar, RemoveGlobal& m) {
  ar(m.id);
}

template <class Archive>
void serialize(Archive& ar, RemoveUser& m) {
  ar(m.user, m.id);
}

}  // namespace qac::wal

namespace qac {

namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t kSegmentMagic = 0x32304C4157434151ull;     // "QACWAL02"
constexpr std::uint64_t kOldSegmentMagic = 0x31304C4157434151ull;  // "QACWAL01": the hand-written format
constexpr std::uint32_t kByteOrderProbe = 0x01020304u;
constexpr std::size_t kHeaderBytes = 8 + 8 + 8 + 4 + 4;
constexpr std::uint32_t kMaxPayload = 1u << 20;  // far above any valid record

template <class T>
void put(std::string& out, T v) {
  out.append(reinterpret_cast<const char*>(&v), sizeof v);
}

// A std::streambuf that appends to a std::string: lets a cereal archive write straight into
// the buffer the record is assembled in.
class StringSink : public std::streambuf {
 public:
  explicit StringSink(std::string& out) : out_(out) {}

 protected:
  std::streamsize xsputn(const char* s, std::streamsize n) override {
    out_.append(s, static_cast<std::size_t>(n));
    return n;
  }
  int_type overflow(int_type ch) override {
    if (!traits_type::eq_int_type(ch, traits_type::eof())) out_.push_back(traits_type::to_char_type(ch));
    return traits_type::not_eof(ch);
  }

 private:
  std::string& out_;
};

// A std::streambuf that reads from memory.
class MemorySource : public std::streambuf {
 public:
  explicit MemorySource(std::string_view s) {
    char* p = const_cast<char*>(s.data());  // never written through: this is an input buffer
    setg(p, p, p + s.size());
  }
};

std::string segment_name(std::uint64_t first_seq) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "wal-%020" PRIu64 ".log", first_seq);
  return buf;
}

}  // namespace

void encode_wal_payload(const WalRecord& rec, std::string& out) {
  out.clear();
  StringSink sink(out);
  std::ostream os(&sink);
  cereal::BinaryOutputArchive ar(os);
  ar(rec.seq, rec.message);
}

bool decode_wal_payload(std::string_view payload, WalRecord& rec) {
  rec = WalRecord{};
  MemorySource source(payload);
  std::istream is(&source);
  try {
    cereal::BinaryInputArchive ar(is);
    ar(rec.seq, rec.message);
  } catch (const cereal::Exception&) {
    return false;  // truncated, or a message kind this version does not know
  }
  return is.peek() == std::char_traits<char>::eof();  // nothing may follow the record
}

bool parse_fsync_policy(const std::string& s, FsyncPolicy& out) {
  if (s == "always") out = FsyncPolicy::Always;
  else if (s == "interval") out = FsyncPolicy::Interval;
  else if (s == "never") out = FsyncPolicy::Never;
  else return false;
  return true;
}

std::vector<WalSegmentFile> list_wal_segments(const std::string& dir) {
  std::vector<WalSegmentFile> out;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    const std::string name = e.path().filename().string();
    std::uint64_t first = 0;
    char tail[8] = {};
    // wal-<20 digits>.log
    if (name.size() == 4 + 20 + 4 && name.compare(0, 4, "wal-") == 0 &&
        std::sscanf(name.c_str(), "wal-%20" SCNu64 "%7s", &first, tail) == 2 &&
        std::strcmp(tail, ".log") == 0)
      out.push_back({first, e.path().string()});
  }
  std::sort(out.begin(), out.end(),
            [](const WalSegmentFile& a, const WalSegmentFile& b) { return a.first_seq < b.first_seq; });
  return out;
}

// ---------------------------------------------------------------- WalWriter

WalWriter::WalWriter(std::string dir, std::uint64_t alphabet_fingerprint, FsyncPolicy policy)
    : dir_(std::move(dir)), fingerprint_(alphabet_fingerprint), policy_(policy) {}

WalWriter::~WalWriter() {
  try {
    sync_if_dirty();
  } catch (...) {
  }
}

void WalWriter::write_header_locked(std::uint64_t first_seq) {
  std::string h;
  put<std::uint64_t>(h, kSegmentMagic);
  put<std::uint64_t>(h, fingerprint_);
  put<std::uint64_t>(h, first_seq);
  put<std::uint32_t>(h, kByteOrderProbe);
  put<std::uint32_t>(h, crc32c(h.data(), h.size()));
  write_all(fd_.get(), h.data(), h.size());
  current_bytes_ = h.size();
}

void WalWriter::open_segment(std::uint64_t first_seq) {
  std::lock_guard<std::mutex> lock(mu_);
  // Rotating an empty segment to the same name would only recreate it.
  if (fd_.valid() && current_first_seq_ == first_seq && current_bytes_ == kHeaderBytes) return;
  if (fd_.valid() && dirty_) {
    fsync_fd(fd_.get());
    dirty_ = false;
  }
  const std::string path = (fs::path(dir_) / segment_name(first_seq)).string();
  Fd fd(::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644));
  if (!fd.valid()) throw_errno("cannot create WAL segment " + path);
  fd_ = std::move(fd);
  current_first_seq_ = first_seq;
  write_header_locked(first_seq);
  // Make the file visible and its header durable, so a later crash never finds
  // records in a file whose name or header is lost.
  if (policy_ != FsyncPolicy::Never) {
    fsync_fd(fd_.get());
    fsync_directory(dir_);
  }
}

void WalWriter::append(const WalRecord& rec) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!fd_.valid()) throw std::runtime_error("WAL is not open");
  scratch_.assign(8, '\0');  // room for [length][crc]; the payload follows
  {
    StringSink sink(scratch_);
    std::ostream os(&sink);
    cereal::BinaryOutputArchive ar(os);
    ar(rec.seq, rec.message);
  }
  const auto len = static_cast<std::uint32_t>(scratch_.size() - 8);
  const std::uint32_t crc = crc32c(scratch_.data() + 8, len);
  std::memcpy(scratch_.data(), &len, 4);
  std::memcpy(scratch_.data() + 4, &crc, 4);
  write_all(fd_.get(), scratch_.data(), scratch_.size());  // one write: records are not interleaved
  current_bytes_ += scratch_.size();
  dirty_ = true;
  if (policy_ == FsyncPolicy::Always) {
    if (::fdatasync(fd_.get()) != 0) throw_errno("fdatasync");
    dirty_ = false;
  }
}

void WalWriter::sync_if_dirty() {
  std::lock_guard<std::mutex> lock(mu_);
  if (!fd_.valid() || !dirty_) return;
  if (::fdatasync(fd_.get()) != 0) throw_errno("fdatasync");
  dirty_ = false;
}

void WalWriter::prune_covered_by(std::uint64_t seq) {
  std::lock_guard<std::mutex> lock(mu_);
  const auto segs = list_wal_segments(dir_);
  // Segment i holds seqs [first_i, first_{i+1} - 1]; the newest segment is the open one.
  bool removed = false;
  for (std::size_t i = 0; i + 1 < segs.size(); ++i) {
    if (segs[i].first_seq == current_first_seq_) continue;
    if (segs[i + 1].first_seq <= seq + 1) {
      std::error_code ec;
      fs::remove(segs[i].path, ec);
      removed = removed || !ec;
    }
  }
  if (removed && policy_ != FsyncPolicy::Never) fsync_directory(dir_);
}

std::uint64_t WalWriter::segment_bytes() const {
  std::lock_guard<std::mutex> lock(mu_);
  return current_bytes_;
}

std::uint64_t WalWriter::total_bytes() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::uint64_t total = 0;
  for (const auto& s : list_wal_segments(dir_)) {
    std::error_code ec;
    const auto sz = fs::file_size(s.path, ec);
    if (!ec) total += sz;
  }
  return total;
}

// ---------------------------------------------------------------- WalReader

WalReader::WalReader(std::string dir, std::uint64_t alphabet_fingerprint, std::uint64_t after_seq)
    : dir_(std::move(dir)), fingerprint_(alphabet_fingerprint), last_seq_(after_seq) {}

WalReader::Result WalReader::read_more(const std::function<void(const WalRecord&)>& fn) {
  Result result;
  for (;;) {
    const auto segs = list_wal_segments(dir_);
    if (segs.empty()) return result;

    if (!started_) {
      // The segment that holds last_seq_ + 1 is the last one starting at or before it.
      std::size_t pick = 0;
      for (std::size_t i = 0; i < segs.size(); ++i)
        if (segs[i].first_seq <= last_seq_ + 1) pick = i;
      cur_first_seq_ = segs[pick].first_seq;
      cur_offset_ = 0;
      started_ = true;
    }

    std::size_t idx = segs.size();
    for (std::size_t i = 0; i < segs.size(); ++i)
      if (segs[i].first_seq == cur_first_seq_) idx = i;
    if (idx == segs.size()) {
      // Our segment was pruned under us; this happens only if a snapshot covered
      // everything we still wanted. Resume at the oldest segment that remains.
      throw std::runtime_error("WAL segment " + segment_name(cur_first_seq_) + " disappeared");
    }
    const bool is_last = idx + 1 == segs.size();
    const std::string& path = segs[idx].path;

    Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd.valid()) throw_errno("cannot open WAL segment " + path);

    auto read_exact = [&](std::uint64_t off, void* dst, std::size_t n) -> bool {
      std::size_t got = 0;
      while (got < n) {
        const ssize_t r = ::pread(fd.get(), static_cast<char*>(dst) + got, n - got,
                                  static_cast<off_t>(off + got));
        if (r < 0) {
          if (errno == EINTR) continue;
          throw_errno("read WAL segment " + path);
        }
        if (r == 0) return false;
        got += static_cast<std::size_t>(r);
      }
      return true;
    };

    bool torn = false;
    if (cur_offset_ == 0) {
      // The old format's header is shorter than the new one: recognize it by its magic alone.
      std::uint64_t first_word = 0;
      if (read_exact(0, &first_word, sizeof first_word) && first_word == kOldSegmentMagic)
        throw std::runtime_error(
            "WAL segment " + path + " is in the old log format (QACWAL01), which this version cannot "
            "read. Start the previous version once and let it take a snapshot so that the log is "
            "covered (or remove the segment if its records are in the latest snapshot), then start "
            "this version again.");
      char h[kHeaderBytes];
      if (!read_exact(0, h, sizeof h)) {
        torn = true;  // header not (completely) written
      } else {
        std::uint64_t magic, fp, first;
        std::uint32_t probe, crc;
        std::memcpy(&magic, h, 8);
        std::memcpy(&fp, h + 8, 8);
        std::memcpy(&first, h + 16, 8);
        std::memcpy(&probe, h + 24, 4);
        std::memcpy(&crc, h + 28, 4);
        if (magic != kSegmentMagic || crc != crc32c(h, 28) || first != cur_first_seq_)
          throw std::runtime_error("WAL segment " + path + " has a damaged header");
        if (probe != kByteOrderProbe)
          throw std::runtime_error("WAL segment " + path + " was written by a machine with a different byte order; "
                                   "the log format is not portable");
        if (fp != fingerprint_)
          throw std::runtime_error("WAL segment " + path +
                                   " was written with a different alphabet");
        cur_offset_ = kHeaderBytes;
      }
    }

    std::string payload;
    WalRecord rec;
    while (!torn) {
      std::uint32_t frame[2];
      if (!read_exact(cur_offset_, frame, sizeof frame)) {
        struct stat st{};
        const bool at_end = ::fstat(fd.get(), &st) == 0 &&
                            static_cast<std::uint64_t>(st.st_size) == cur_offset_;
        torn = !at_end;  // a partial length/crc prefix is a torn write
        break;
      }
      if (frame[0] == 0 || frame[0] > kMaxPayload) {
        torn = true;
        break;
      }
      payload.resize(frame[0]);
      if (!read_exact(cur_offset_ + 8, payload.data(), payload.size()) ||
          crc32c(payload.data(), payload.size()) != frame[1] ||
          !decode_wal_payload(payload, rec)) {
        torn = true;
        break;
      }
      cur_offset_ += 8 + payload.size();
      if (rec.seq <= last_seq_) continue;  // already covered by the snapshot
      if (rec.seq != last_seq_ + 1)
        throw std::runtime_error("WAL gap in " + path + ": expected record " +
                                 std::to_string(last_seq_ + 1) + ", found " +
                                 std::to_string(rec.seq));
      fn(rec);
      last_seq_ = rec.seq;
      ++result.delivered;
    }

    if (torn) {
      if (!is_last)
        throw std::runtime_error("WAL segment " + path + " is damaged at byte " +
                                 std::to_string(cur_offset_) + " (not the newest segment)");
      result.torn_tail = true;
      result.torn_path = path;
      result.torn_offset = cur_offset_;
      return result;
    }
    if (is_last) return result;  // caught up with the end of the log
    cur_first_seq_ = segs[idx + 1].first_seq;  // finished this segment, continue with the next
    cur_offset_ = 0;
  }
}

}  // namespace qac
