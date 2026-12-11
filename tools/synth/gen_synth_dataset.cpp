// Synthetic nested-document generator for the a.b.c1..c10 benchmark.
//
// Schema: {"a": [ {"b": [ {"c1": u64, ..., "c10": u64}, ... ]}, ... ]}
// Query oracle computed while generating:
//   sum(c7) over all b elements with c3 even, modulo 1e9+7.
//
// Output: one JSON object per line (JSON Lines), files named part_XXXXX.jsonl,
// plus manifest.json with parameters, per-file byte/sum/count records, and the
// global oracle. Deterministic for a fixed seed.
//
// Build: g++ -O3 -std=c++17 -pthread tools/synth/gen_synth_dataset.cpp -o build_release/gen_synth

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t kMod = 1000000007ULL; // 1e9+7

struct Options {
  std::string out_dir = "output/synth_data";
  uint64_t docs = 10000;
  int files = 8;
  int a_count = 10;
  int b_count = 10;
  uint64_t max_value = 9; // values are uniform in [0, max_value]
  uint64_t seed = 42;
  int threads = 8;
  bool emit_doc_id = false;
};

struct FileResult {
  std::string name;
  uint64_t docs = 0;
  uint64_t bytes = 0;
  uint64_t selected = 0;
  uint64_t sum = 0;
};

inline uint64_t splitmix64(uint64_t& x) {
  uint64_t z = (x += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

inline uint64_t next_value(uint64_t& state, uint64_t max_value) {
  // Inclusive range [0, max_value]. Modulo bias is irrelevant for the benchmark.
  return splitmix64(state) % (max_value + 1);
}

inline void append_u64(std::string& out, uint64_t v) {
  char buf[24];
  auto res = std::to_chars(buf, buf + sizeof(buf), v);
  out.append(buf, res.ptr);
}

std::string make_doc(uint64_t doc_id, bool emit_doc_id, int a_count, int b_count, uint64_t max_value,
                     uint64_t& rng, uint64_t& file_sum, uint64_t& file_selected) {
  std::string out;
  out.reserve(static_cast<size_t>(a_count) * b_count * 10 * 12 + 64);
  out += '{';
  if (emit_doc_id) {
    out += "\"doc_id\":";
    append_u64(out, doc_id);
    out += ',';
  }
  out += "\"a\":[";
  for (int ai = 0; ai < a_count; ++ai) {
    if (ai) out += ',';
    out += "{\"b\":[";
    for (int bi = 0; bi < b_count; ++bi) {
      if (bi) out += ',';
      out += '{';
      uint64_t c3 = 0;
      uint64_t c7 = 0;
      for (int ci = 1; ci <= 10; ++ci) {
        uint64_t v = next_value(rng, max_value);
        if (ci == 3) c3 = v;
        if (ci == 7) c7 = v;
        if (ci > 1) out += ',';
        out += "\"c";
        append_u64(out, static_cast<uint64_t>(ci));
        out += "\":";
        append_u64(out, v);
      }
      out += '}';
      if ((c3 & 1ULL) == 0) {
        file_sum = (file_sum + (c7 % kMod)) % kMod;
        ++file_selected;
      }
    }
    out += "]}";
  }
  out += "]}";
  return out;
}

void write_file(const Options& opt, int file_index, const std::string& path,
                FileResult& result) {
  const uint64_t docs_in_file =
      opt.docs / static_cast<uint64_t>(opt.files) +
      (static_cast<uint64_t>(file_index) < (opt.docs % static_cast<uint64_t>(opt.files)) ? 1 : 0);
  if (docs_in_file == 0) {
    result.name = path;
    return;
  }
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) {
    std::fprintf(stderr, "cannot open %s\n", path.c_str());
    std::exit(2);
  }
  std::vector<char> io_buf(1 << 20);
  std::setvbuf(f, io_buf.data(), _IOFBF, io_buf.size());

  uint64_t rng = opt.seed ^ (0xD1B54A32D192ED03ULL * (static_cast<uint64_t>(file_index) + 1));
  uint64_t file_sum = 0, file_selected = 0, bytes = 0;
  const uint64_t base_doc_id =
      (opt.docs / static_cast<uint64_t>(opt.files)) * static_cast<uint64_t>(file_index) +
      std::min<uint64_t>(static_cast<uint64_t>(file_index), opt.docs % static_cast<uint64_t>(opt.files));
  std::string chunk;
  chunk.reserve(1 << 20);
  for (uint64_t d = 0; d < docs_in_file; ++d) {
    chunk += make_doc(base_doc_id + d + 1, opt.emit_doc_id, opt.a_count, opt.b_count,
                      opt.max_value, rng, file_sum, file_selected);
    chunk += '\n';
    if (chunk.size() >= (1 << 20)) {
      bytes += std::fwrite(chunk.data(), 1, chunk.size(), f);
      chunk.clear();
    }
  }
  if (!chunk.empty()) bytes += std::fwrite(chunk.data(), 1, chunk.size(), f);
  std::fclose(f);

  result.name = path;
  result.docs = docs_in_file;
  result.bytes = bytes;
  result.selected = file_selected;
  result.sum = file_sum;
}

} // namespace

int main(int argc, char** argv) {
  Options opt;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&](const char* name) -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", name);
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--out") opt.out_dir = next("--out");
    else if (a == "--docs") opt.docs = std::stoull(next("--docs"));
    else if (a == "--files") opt.files = std::stoi(next("--files"));
    else if (a == "--a") opt.a_count = std::stoi(next("--a"));
    else if (a == "--b") opt.b_count = std::stoi(next("--b"));
    else if (a == "--max-value") opt.max_value = std::stoull(next("--max-value"));
    else if (a == "--seed") opt.seed = std::stoull(next("--seed"));
    else if (a == "--threads") opt.threads = std::stoi(next("--threads"));
    else if (a == "--doc-id") opt.emit_doc_id = true;
    else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }
  if (opt.files < 1 || opt.a_count < 1 || opt.b_count < 1 || opt.threads < 1) {
    std::fprintf(stderr, "invalid options\n");
    return 2;
  }
  std::filesystem::create_directories(opt.out_dir);

  std::vector<FileResult> results(opt.files);
  std::atomic<int> next_file{0};
  auto worker = [&]() {
    while (true) {
      int fi = next_file.fetch_add(1);
      if (fi >= opt.files) break;
      char name[64];
      std::snprintf(name, sizeof(name), "part_%05d.jsonl", fi);
      write_file(opt, fi, opt.out_dir + "/" + name, results[fi]);
    }
  };
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<std::thread> pool;
  for (int t = 0; t < std::min(opt.threads, opt.files); ++t) pool.emplace_back(worker);
  for (auto& th : pool) th.join();
  const auto t1 = std::chrono::steady_clock::now();

  uint64_t total_docs = 0, total_bytes = 0, total_selected = 0, total_sum = 0;
  for (const auto& r : results) {
    total_docs += r.docs;
    total_bytes += r.bytes;
    total_selected += r.selected;
    total_sum = (total_sum + r.sum) % kMod;
  }
  const double seconds =
      std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count() / 1000.0;

  std::ofstream mf(opt.out_dir + "/manifest.json");
  mf << "{\n";
  mf << "  \"generator\": \"gen_synth_dataset\",\n";
  mf << "  \"seed\": " << opt.seed << ",\n";
  mf << "  \"files\": " << opt.files << ",\n";
  mf << "  \"docs\": " << total_docs << ",\n";
  mf << "  \"a_count\": " << opt.a_count << ",\n";
  mf << "  \"b_count\": " << opt.b_count << ",\n";
  mf << "  \"max_value\": " << opt.max_value << ",\n";
  mf << "  \"doc_id_field\": " << (opt.emit_doc_id ? "true" : "false") << ",\n";
  mf << "  \"modulus\": " << kMod << ",\n";
  mf << "  \"b_elements\": " << total_docs * opt.a_count * opt.b_count << ",\n";
  mf << "  \"selected_b\": " << total_selected << ",\n";
  mf << "  \"sum_c7_mod\": " << total_sum << ",\n";
  mf << "  \"bytes\": " << total_bytes << ",\n";
  mf << "  \"seconds\": " << seconds << ",\n";
  mf << "  \"files_detail\": [\n";
  for (size_t i = 0; i < results.size(); ++i) {
    const auto& r = results[i];
    mf << "    {\"name\": \"" << r.name << "\", \"docs\": " << r.docs
       << ", \"bytes\": " << r.bytes << ", \"selected\": " << r.selected
       << ", \"sum\": " << r.sum << "}";
    mf << (i + 1 == results.size() ? "\n" : ",\n");
  }
  mf << "  ]\n}\n";
  mf.close();

  std::printf(
      "generated docs=%llu files=%d bytes=%llu (%.2f GB) selected_b=%llu "
      "sum_mod=%llu seconds=%.1f\n",
      static_cast<unsigned long long>(total_docs), opt.files,
      static_cast<unsigned long long>(total_bytes),
      static_cast<double>(total_bytes) / 1e9,
      static_cast<unsigned long long>(total_selected),
      static_cast<unsigned long long>(total_sum), seconds);
  return 0;
}
