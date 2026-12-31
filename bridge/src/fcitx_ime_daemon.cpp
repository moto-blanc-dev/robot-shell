/*
 * robot-fcitx-ime — System-level Fcitx5 / libime Chinese Pinyin Engine Daemon
 * for Robot Shell (LineageOS 23.2 LatinIME on mainline Arch Linux Wayland).
 *
 * Exposes NDJSON over AF_UNIX SOCK_STREAM at /run/robot-bridge/ime.sock (0666),
 * directly powered by upstream libime (PinyinIME, PinyinContext, UserLanguageModel,
 * PinyinPrediction) and system/user fcitx5 Pinyin dictionaries (sc.dict, extb.dict,
 * zh_CN.lm, zh_CN.lm.predict, system fcitx5 pinyin dictionaries (including
 * fcitx5-pinyin-zhwiki), and ~/.local/share/fcitx5/pinyin/{user.dict,user.history}).
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <systemd/sd-daemon.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include <libime/core/languagemodel.h>
#include <libime/core/userlanguagemodel.h>
#include <libime/pinyin/pinyincontext.h>
#include <libime/pinyin/pinyincorrectionprofile.h>
#include <libime/pinyin/pinyindictionary.h>
#include <libime/pinyin/pinyinencoder.h>
#include <libime/pinyin/pinyinime.h>
#include <libime/pinyin/pinyinprediction.h>
#include <libime/pinyin/shuangpinprofile.h>

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxLineBytes = 65536;
constexpr int kMaxClients = 32;
constexpr size_t kDefaultCandLimit = 60;
constexpr size_t kMaxCandLimit = 200;
constexpr size_t kDefaultPredictLimit = 20;
constexpr int kSaveDebounceSec = 25;

std::atomic<bool> g_stop{false};
std::atomic<int> g_listen_fd{-1};

void on_signal(int) {
    g_stop.store(true);
    int fd = g_listen_fd.load();
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
    }
}

// ---------------------------------------------------------------------------
// Minimal, strict UTF-8 JSON serializer & flat-object parser
// ---------------------------------------------------------------------------

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

void append_utf8(std::string &out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

struct JsonRequest {
    std::unordered_map<std::string, std::string> strings;
    std::unordered_map<std::string, long long> ints;
    std::unordered_map<std::string, bool> bools;
    std::unordered_map<std::string, std::vector<std::string>> arrays;

    std::string get_str(const std::string &k, const std::string &def = "") const {
        auto it = strings.find(k);
        return it != strings.end() ? it->second : def;
    }
    long long get_int(const std::string &k, long long def = 0) const {
        auto it = ints.find(k);
        return it != ints.end() ? it->second : def;
    }
    std::optional<bool> get_bool_opt(const std::string &k) const {
        auto it = bools.find(k);
        if (it == bools.end()) return std::nullopt;
        return it->second;
    }
    bool get_bool(const std::string &k, bool def = false) const {
        auto it = bools.find(k);
        return it != bools.end() ? it->second : def;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view s) : s_(s) {}

    bool parse_object(JsonRequest &req) {
        skip_ws();
        if (!consume('{')) return false;
        skip_ws();
        if (peek() == '}') {
            pos_++;
            return true;
        }
        while (pos_ < s_.size()) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (!consume(':')) return false;
            skip_ws();
            if (!parse_value(key, req)) return false;
            skip_ws();
            if (consume(',')) continue;
            if (consume('}')) return true;
            return false;
        }
        return false;
    }

private:
    std::string_view s_;
    size_t pos_ = 0;

    char peek() const { return pos_ < s_.size() ? s_[pos_] : '\0'; }
    bool consume(char c) {
        if (pos_ < s_.size() && s_[pos_] == c) {
            pos_++;
            return true;
        }
        return false;
    }
    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) {
            pos_++;
        }
    }

    bool parse_hex4(uint32_t &out) {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; i++) {
            char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = v;
        return true;
    }

    bool parse_string(std::string &out) {
        if (!consume('"')) return false;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char e = s_[pos_++];
                switch (e) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 6 <= s_.size() &&
                        s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!parse_hex4(low)) return false;
                        if (low >= 0xDC00 && low <= 0xDFFF) {
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    out.push_back(e);
                    break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool skip_unknown() {
        skip_ws();
        char c = peek();
        if (c == '"') {
            std::string dummy;
            return parse_string(dummy);
        }
        if (c == '{') {
            pos_++;
            int depth = 1;
            while (pos_ < s_.size() && depth > 0) {
                if (s_[pos_] == '"') {
                    std::string dummy;
                    if (!parse_string(dummy)) return false;
                } else if (s_[pos_] == '{') {
                    depth++; pos_++;
                } else if (s_[pos_] == '}') {
                    depth--; pos_++;
                } else {
                    pos_++;
                }
            }
            return depth == 0;
        }
        if (c == '[') {
            pos_++;
            int depth = 1;
            while (pos_ < s_.size() && depth > 0) {
                if (s_[pos_] == '"') {
                    std::string dummy;
                    if (!parse_string(dummy)) return false;
                } else if (s_[pos_] == '[') {
                    depth++; pos_++;
                } else if (s_[pos_] == ']') {
                    depth--; pos_++;
                } else {
                    pos_++;
                }
            }
            return depth == 0;
        }
        while (pos_ < s_.size() && s_[pos_] != ',' && s_[pos_] != '}' && s_[pos_] != ']' &&
               !std::isspace(static_cast<unsigned char>(s_[pos_]))) {
            pos_++;
        }
        return true;
    }

    bool parse_value(const std::string &key, JsonRequest &req) {
        char c = peek();
        if (c == '"') {
            std::string val;
            if (!parse_string(val)) return false;
            req.strings[key] = std::move(val);
            return true;
        }
        if (c == '[') {
            pos_++;
            std::vector<std::string> arr;
            skip_ws();
            if (consume(']')) {
                req.arrays[key] = std::move(arr);
                return true;
            }
            while (pos_ < s_.size()) {
                skip_ws();
                if (peek() == '"') {
                    std::string item;
                    if (!parse_string(item)) return false;
                    arr.push_back(std::move(item));
                } else {
                    if (!skip_unknown()) return false;
                }
                skip_ws();
                if (consume(',')) continue;
                if (consume(']')) {
                    req.arrays[key] = std::move(arr);
                    return true;
                }
                return false;
            }
            return false;
        }
        if (s_.substr(pos_, 4) == "true") {
            pos_ += 4;
            req.bools[key] = true;
            return true;
        }
        if (s_.substr(pos_, 5) == "false") {
            pos_ += 5;
            req.bools[key] = false;
            return true;
        }
        if (s_.substr(pos_, 4) == "null") {
            pos_ += 4;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            size_t start = pos_;
            if (s_[pos_] == '-') pos_++;
            while (pos_ < s_.size() &&
                   (std::isdigit(static_cast<unsigned char>(s_[pos_])) ||
                    s_[pos_] == '.' || s_[pos_] == 'e' || s_[pos_] == 'E' ||
                    s_[pos_] == '+' || s_[pos_] == '-')) {
                pos_++;
            }
            try {
                req.ints[key] = std::stoll(std::string(s_.substr(start, pos_ - start)));
            } catch (...) {
                req.ints[key] = 0;
            }
            return true;
        }
        return skip_unknown();
    }
};

// ---------------------------------------------------------------------------
// Chinese Punctuation Table (official fcitx5 punc.mb.zh_CN + built-in default)
// ---------------------------------------------------------------------------

struct PunctEntry {
    std::string primary;
    std::string closing; // non-empty for paired quotes (“/”, ‘/’)
};

class PunctuationMap {
public:
    void load_default_and_file(const std::string &path) {
        // Official fcitx5-chinese-addons zh_CN punctuation defaults
        entries_[","] = {"，", ""};
        entries_["."] = {"。", ""};
        entries_["?"] = {"？", ""};
        entries_["!"] = {"！", ""};
        entries_[":"] = {"：", ""};
        entries_[";"] = {"；", ""};
        entries_["\""] = {"“", "”"};
        entries_["'"] = {"‘", "’"};
        entries_["<"] = {"《", ""};
        entries_[">"] = {"》", ""};
        entries_["\\"] = {"、", ""};
        entries_["^"] = {"……", ""};
        entries_["_"] = {"——", ""};
        entries_["("] = {"（", ""};
        entries_[")"] = {"）", ""};
        entries_["["] = {"【", ""};
        entries_["]"] = {"】", ""};
        entries_["$"] = {"￥", ""};
        entries_["~"] = {"～", ""};
        entries_["`"] = {"·", ""};

        std::ifstream f(path);
        if (!f.is_open()) return;

        std::set<std::string> seen_file;
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream iss(line);
            std::string key, v1, v2;
            if (!(iss >> key >> v1)) continue;
            iss >> v2;
            if (seen_file.count(key)) continue; // keep primary entry (matching fcitx5)
            seen_file.insert(key);
            if (!v2.empty()) {
                entries_[key] = {v1, v2};
            } else if (v1 != key) {
                entries_[key] = {v1, ""};
            }
        }
    }

    std::string map(const std::string &key, bool after_digit,
                    std::unordered_map<std::string, bool> &pair_state) const {
        if (after_digit && (key == "." || key == ":" || key == ",")) {
            return key;
        }
        auto it = entries_.find(key);
        if (it == entries_.end()) return key;
        if (!it->second.closing.empty()) {
            bool &open = pair_state[key];
            open = !open;
            return open ? it->second.primary : it->second.closing;
        }
        return it->second.primary;
    }

private:
    std::unordered_map<std::string, PunctEntry> entries_;
};

// ---------------------------------------------------------------------------
// Shared LibIME Pinyin Engine Manager
// ---------------------------------------------------------------------------

struct EngineConfig {
    std::string socket_path = "/run/robot-bridge/ime.sock";
    std::string user_dir;
    std::string lm_path;
    std::string sys_dict_path = "/usr/share/libime/sc.dict";
    std::string extb_dict_path = "/usr/share/libime/extb.dict";
    std::string punct_path = "/usr/share/fcitx5/punctuation/punc.mb.zh_CN";
    std::vector<std::string> extra_dict_dirs;
};

struct RuntimeOptions {
    bool fuzzy_enabled = false;
    bool correction_enabled = true;
    std::string shuangpin_scheme = "none";

    bool operator==(const RuntimeOptions &other) const = default;
};

struct ClientSession;

class FcitxImeEngine {
public:
    explicit FcitxImeEngine(EngineConfig cfg) : cfg_(std::move(cfg)) {
        punct_.load_default_and_file(cfg_.punct_path);
    }

    bool init() {
        std::lock_guard<std::mutex> lk(mu_);
        return load_locked();
    }

    bool reload_dicts() {
        std::lock_guard<std::mutex> lk(mu_);
        if (!ime_) return load_locked();
        clear_sessions_for_reload_locked();
        auto *dict = ime_->dict();
        if (!dict) return false;
        dict->removeAll(); // removes indices >= UserDict + 1, keeps SystemDict & UserDict
        loaded_dicts_.clear();
        loaded_dicts_.push_back("sc");
        load_extra_dicts_locked(*dict);
        return true;
    }

    void apply_options(const RuntimeOptions &opt) {
        std::lock_guard<std::mutex> lk(mu_);
        if (options_applied_ && opt == options_) {
            return; // No-op: avoid firing optionChanged() and wiping active PinyinContexts
        }
        options_ = opt;
        apply_options_locked();
    }

    RuntimeOptions options() const {
        std::lock_guard<std::mutex> lk(mu_);
        return options_;
    }

    bool is_ready() const {
        std::lock_guard<std::mutex> lk(mu_);
        return ready_;
    }

    std::vector<std::string> loaded_dicts() const {
        std::lock_guard<std::mutex> lk(mu_);
        return loaded_dicts_;
    }

    std::string map_punct(const std::string &key, bool after_digit,
                          std::unordered_map<std::string, bool> &pair_state) const {
        return punct_.map(key, after_digit, pair_state);
    }

    void mark_dirty_locked() {
        dirty_ = true;
        last_dirty_ = std::chrono::steady_clock::now();
    }

    void maybe_save_periodic() {
        std::string dict_bytes, hist_bytes;
        if (!snapshot_user_data_if_due(true, dict_bytes, hist_bytes)) return;
        write_user_data_files(dict_bytes, hist_bytes);
    }

    void save_now() {
        std::string dict_bytes, hist_bytes;
        if (!snapshot_user_data_if_due(false, dict_bytes, hist_bytes)) return;
        write_user_data_files(dict_bytes, hist_bytes);
    }

    void register_session_locked(ClientSession *sess) {
        if (sess) sessions_.insert(sess);
    }

    void unregister_session_locked(ClientSession *sess) {
        if (sess) sessions_.erase(sess);
    }

    // Acquire engine lock & raw pointers for session operations
    std::mutex &mutex() { return mu_; }
    libime::PinyinIME *ime_locked() { return ime_.get(); }
    libime::PinyinPrediction *prediction_locked() { return prediction_.get(); }
    bool use_shuangpin_locked() const { return options_.shuangpin_scheme != "none"; }

private:
    EngineConfig cfg_;
    RuntimeOptions options_;
    PunctuationMap punct_;

    mutable std::mutex mu_;
    std::mutex save_io_mu_;
    std::unique_ptr<libime::PinyinIME> ime_;
    std::unique_ptr<libime::PinyinPrediction> prediction_;
    std::shared_ptr<libime::PinyinCorrectionProfile> qwerty_correction_;
    std::vector<std::string> loaded_dicts_;
    std::set<ClientSession *> sessions_;
    bool ready_ = false;
    bool options_applied_ = false;
    bool dirty_ = false;
    std::chrono::steady_clock::time_point last_dirty_{};

    void clear_sessions_for_reload_locked();

    static void atomic_save_bytes(const fs::path &target, const std::string &bytes) {
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        fs::path tmp = target;
        tmp += ".tmp";
        {
            std::ofstream out(tmp, std::ios::out | std::ios::binary | std::ios::trunc);
            if (!out.is_open()) return;
            if (!bytes.empty()) {
                out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            }
            out.flush();
            if (!out.good()) return;
        }
        fs::rename(tmp, target, ec);
    }

    // Serialize user dict & history into RAM while briefly holding mu_, so disk I/O
    // never stalls keystroke RPCs on ime.sock.
    bool snapshot_user_data_if_due(bool check_debounce,
                                   std::string &dict_bytes,
                                   std::string &hist_bytes) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!dirty_ || !ime_) return false;
        if (cfg_.user_dir.empty()) {
            dirty_ = false;
            return false;
        }
        if (check_debounce) {
            auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::seconds>(now - last_dirty_).count() <
                kSaveDebounceSec) {
                return false;
            }
        }
        try {
            std::ostringstream dict_ss(std::ios::out | std::ios::binary);
            std::ostringstream hist_ss(std::ios::out | std::ios::binary);
            ime_->dict()->save(libime::PinyinDictionary::UserDict, dict_ss,
                               libime::PinyinDictFormat::Binary);
            ime_->model()->save(hist_ss);
            dict_bytes = dict_ss.str();
            hist_bytes = hist_ss.str();
            dirty_ = false;
            return true;
        } catch (const std::exception &e) {
            std::fprintf(stderr, "robot-fcitx-ime: serialize user data failed: %s\n", e.what());
            return false;
        }
    }

    void write_user_data_files(const std::string &dict_bytes, const std::string &hist_bytes) {
        if (cfg_.user_dir.empty()) return;
        std::lock_guard<std::mutex> iolk(save_io_mu_);
        try {
            fs::path user_dict = fs::path(cfg_.user_dir) / "user.dict";
            fs::path user_hist = fs::path(cfg_.user_dir) / "user.history";
            atomic_save_bytes(user_dict, dict_bytes);
            atomic_save_bytes(user_hist, hist_bytes);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "robot-fcitx-ime: save user data failed: %s\n", e.what());
        }
    }

    void load_dict_file_locked(libime::PinyinDictionary &dict, const fs::path &p) {
        std::error_code ec;
        if (!fs::is_regular_file(p, ec)) return;
        std::string name = p.filename().string();
        if (name.ends_with(".disable") || name.ends_with(".tmp")) return;

        libime::PinyinDictFormat fmt;
        if (p.extension() == ".dict") {
            fmt = libime::PinyinDictFormat::Binary;
        } else if (p.extension() == ".txt") {
            fmt = libime::PinyinDictFormat::Text;
        } else {
            return;
        }

        size_t idx = dict.dictSize();
        dict.addEmptyDict();
        try {
            dict.load(idx, p.c_str(), fmt);
            loaded_dicts_.push_back(p.stem().string());
            std::fprintf(stderr, "robot-fcitx-ime: loaded dict [%zu] %s\n",
                         idx, p.c_str());
        } catch (const std::exception &e) {
            std::fprintf(stderr, "robot-fcitx-ime: failed to load %s: %s\n",
                         p.c_str(), e.what());
            dict.clear(idx);
        }
    }

    void load_extra_dicts_locked(libime::PinyinDictionary &dict) {
        if (!cfg_.extb_dict_path.empty()) {
            load_dict_file_locked(dict, fs::path(cfg_.extb_dict_path));
        }

        std::set<std::string> seen_dirs;
        for (const auto &dir_str : cfg_.extra_dict_dirs) {
            if (dir_str.empty() || !seen_dirs.insert(dir_str).second) continue;
            fs::path dir(dir_str);
            std::error_code ec;
            if (!fs::is_directory(dir, ec)) continue;
            std::vector<fs::path> files;
            for (const auto &entry : fs::directory_iterator(dir, ec)) {
                if (entry.is_regular_file(ec)) {
                    files.push_back(entry.path());
                }
            }
            std::sort(files.begin(), files.end());
            for (const auto &p : files) {
                load_dict_file_locked(dict, p);
            }
        }
    }

    void apply_options_locked() {
        if (!ime_) return;

        libime::PinyinFuzzyFlags flags =
            libime::PinyinFuzzyFlags{libime::PinyinFuzzyFlag::CommonTypo} |
            libime::PinyinFuzzyFlag::V_U |
            libime::PinyinFuzzyFlag::VE_UE |
            libime::PinyinFuzzyFlag::Inner |
            libime::PinyinFuzzyFlag::InnerShort |
            libime::PinyinFuzzyFlag::PartialFinal;

        if (options_.fuzzy_enabled) {
            flags |= libime::PinyinFuzzyFlag::Z_ZH;
            flags |= libime::PinyinFuzzyFlag::C_CH;
            flags |= libime::PinyinFuzzyFlag::S_SH;
            flags |= libime::PinyinFuzzyFlag::AN_ANG;
            flags |= libime::PinyinFuzzyFlag::EN_ENG;
            flags |= libime::PinyinFuzzyFlag::IN_ING;
            flags |= libime::PinyinFuzzyFlag::L_N;
            flags |= libime::PinyinFuzzyFlag::IAN_IANG;
            flags |= libime::PinyinFuzzyFlag::UAN_UANG;
        }

        if (options_.correction_enabled) {
            flags |= libime::PinyinFuzzyFlag::Correction;
            ime_->setCorrectionProfile(qwerty_correction_);
        } else {
            ime_->setCorrectionProfile(nullptr);
        }

        if (options_.shuangpin_scheme != "none") {
            flags |= libime::PinyinFuzzyFlag::PartialSp;
            libime::ShuangpinBuiltinProfile sp = libime::ShuangpinBuiltinProfile::Ziranma;
            if (options_.shuangpin_scheme == "xiaohe") {
                sp = libime::ShuangpinBuiltinProfile::Xiaohe;
            } else if (options_.shuangpin_scheme == "ms") {
                sp = libime::ShuangpinBuiltinProfile::MS;
            } else if (options_.shuangpin_scheme == "ziguang") {
                sp = libime::ShuangpinBuiltinProfile::Ziguang;
            } else if (options_.shuangpin_scheme == "abc") {
                sp = libime::ShuangpinBuiltinProfile::ABC;
            } else if (options_.shuangpin_scheme == "pinyin_jiajia") {
                sp = libime::ShuangpinBuiltinProfile::PinyinJiajia;
            } else if (options_.shuangpin_scheme == "zhongwenzhixing") {
                sp = libime::ShuangpinBuiltinProfile::Zhongwenzhixing;
            } else if (options_.shuangpin_scheme == "gb") {
                sp = libime::ShuangpinBuiltinProfile::GB;
            }
            const auto *corr = options_.correction_enabled ? qwerty_correction_.get() : nullptr;
            ime_->setShuangpinProfile(std::make_shared<libime::ShuangpinProfile>(sp, corr));
        } else {
            ime_->setShuangpinProfile(nullptr);
        }

        ime_->setFuzzyFlags(flags);
        options_applied_ = true;
    }

    bool load_locked() {
        auto t0 = std::chrono::steady_clock::now();
        try {
            auto dict = std::make_unique<libime::PinyinDictionary>();
            dict->load(libime::PinyinDictionary::SystemDict, cfg_.sys_dict_path.c_str(),
                       libime::PinyinDictFormat::Binary);
            loaded_dicts_.clear();
            loaded_dicts_.push_back("sc");

            // Load persistent fcitx5 user dictionary if present
            if (!cfg_.user_dir.empty()) {
                fs::path user_dict = fs::path(cfg_.user_dir) / "user.dict";
                std::error_code ec;
                if (fs::is_regular_file(user_dict, ec)) {
                    try {
                        dict->load(libime::PinyinDictionary::UserDict, user_dict.c_str(),
                                   libime::PinyinDictFormat::Binary);
                        std::fprintf(stderr, "robot-fcitx-ime: loaded user dict %s\n",
                                     user_dict.c_str());
                    } catch (const std::exception &e) {
                        std::fprintf(stderr, "robot-fcitx-ime: ignoring corrupt user.dict: %s\n",
                                     e.what());
                    }
                }
            }

            // Load extb + system & user extra dictionaries (e.g. zhwiki.dict, moegirl.dict)
            load_extra_dicts_locked(*dict);

            // Load KenLM language model + prediction trie
            std::shared_ptr<const libime::StaticLanguageModelFile> lm_file;
            if (!cfg_.lm_path.empty()) {
                lm_file = std::make_shared<libime::StaticLanguageModelFile>(cfg_.lm_path.c_str());
            } else {
                try {
                    lm_file = libime::DefaultLanguageModelResolver::instance()
                                  .languageModelFileForLanguage("zh_CN");
                } catch (...) {
                    lm_file = std::make_shared<libime::StaticLanguageModelFile>(
                        "/usr/lib/libime/zh_CN.lm");
                }
            }
            auto model = std::make_unique<libime::UserLanguageModel>(lm_file);

            // Load persistent fcitx5 user history bigram if present
            if (!cfg_.user_dir.empty()) {
                fs::path user_hist = fs::path(cfg_.user_dir) / "user.history";
                std::error_code ec;
                if (fs::is_regular_file(user_hist, ec)) {
                    std::ifstream in(user_hist, std::ios::in | std::ios::binary);
                    if (in.is_open()) {
                        try {
                            model->load(in);
                            std::fprintf(stderr, "robot-fcitx-ime: loaded user history %s\n",
                                         user_hist.c_str());
                        } catch (const std::exception &e) {
                            std::fprintf(stderr,
                                         "robot-fcitx-ime: ignoring corrupt user.history: %s\n",
                                         e.what());
                        }
                    }
                }
            }

            qwerty_correction_ = std::make_shared<libime::PinyinCorrectionProfile>(
                libime::BuiltinPinyinCorrectionProfile::Qwerty);

            ime_ = std::make_unique<libime::PinyinIME>(std::move(dict), std::move(model));
            ime_->setNBest(2);
            ime_->setBeamSize(20);
            ime_->setFrameSize(50);
            ime_->setWordCandidateLimit(15);
            ime_->setPartialLongWordLimit(2);
            ime_->setPreeditMode(libime::PinyinPreeditMode::Pinyin);

            apply_options_locked();

            prediction_ = std::make_unique<libime::PinyinPrediction>();
            prediction_->setUserLanguageModel(ime_->model());
            prediction_->setPinyinDictionary(ime_->dict());

            ready_ = true;
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
            std::fprintf(stderr,
                         "robot-fcitx-ime: ready in %lld ms (%zu dicts loaded)\n",
                         static_cast<long long>(ms), loaded_dicts_.size());
            return true;
        } catch (const std::exception &e) {
            std::fprintf(stderr, "robot-fcitx-ime: FATAL init error: %s\n", e.what());
            ready_ = false;
            return false;
        }
    }
};

// ---------------------------------------------------------------------------
// Per-client Pinyin Session
// ---------------------------------------------------------------------------

struct ClientSession {
    FcitxImeEngine *engine = nullptr;
    std::unique_ptr<libime::PinyinContext> ctx;
    std::vector<libime::HistoryBigram::WordWithCode> last_words_with_code;
    std::vector<std::string> last_words;
    std::unordered_map<std::string, bool> punct_pair_state;

    explicit ClientSession(FcitxImeEngine *eng) : engine(eng) {}

    ClientSession(const ClientSession &) = delete;
    ClientSession &operator=(const ClientSession &) = delete;

    ~ClientSession() {
        if (engine) {
            // PinyinContext unsubscribes from PinyinIME::optionChanged on destruction;
            // hold engine->mutex() to prevent racing apply_options() / other clients.
            std::lock_guard<std::mutex> lk(engine->mutex());
            engine->unregister_session_locked(this);
            ctx.reset();
        }
    }

    void ensure_context_locked() {
        if (!ctx && engine && engine->ime_locked()) {
            ctx = std::make_unique<libime::PinyinContext>(engine->ime_locked());
            ctx->setMaxSentenceLength(32);
            engine->register_session_locked(this);
        }
        if (ctx && engine) {
            ctx->setUseShuangpin(engine->use_shuangpin_locked());
        }
    }

    void clear_for_reload_locked() {
        if (ctx) {
            ctx->clear();
            ctx->clearContextWords();
        }
        last_words.clear();
        last_words_with_code.clear();
    }
};

void FcitxImeEngine::clear_sessions_for_reload_locked() {
    for (ClientSession *sess : sessions_) {
        if (sess) {
            sess->clear_for_reload_locked();
        }
    }
}

std::string serialize_context_state(long long req_id, const libime::PinyinContext &ctx,
                                    size_t limit, size_t offset) {
    const auto &cands = ctx.candidates();
    auto preedit_pair = ctx.preeditWithCursor();
    std::string raw = ctx.userInput();
    std::string selected = ctx.selectedSentence();
    std::string sentence = ctx.sentence();

    std::ostringstream oss;
    oss << "{\"id\":" << req_id
        << ",\"ok\":true"
        << ",\"done\":false"
        << ",\"raw\":" << json_escape(raw)
        << ",\"preedit\":" << json_escape(preedit_pair.first)
        << ",\"cursor\":" << preedit_pair.second
        << ",\"selected\":" << json_escape(selected)
        << ",\"sentence\":" << json_escape(sentence)
        << ",\"total\":" << cands.size()
        << ",\"candidates\":[";

    size_t end = std::min(cands.size(), offset + limit);
    bool first = true;
    for (size_t i = offset; i < end; i++) {
        if (!first) oss << ',';
        first = false;
        oss << json_escape(cands[i].toString());
    }
    oss << "]}\n";
    return oss.str();
}

static bool is_prediction_noise(std::string_view s) {
    if (s.empty()) return true;
    static const std::set<std::string_view> kPunct = {
        "，", "。", "、", "！", "？", "；", "：", "“", "”", "‘", "’",
        "（", "）", "【", "】", "《", "》", "—", "——", "…", "……", "·",
        ",", ".", "!", "?", ";", ":", "\"", "'", "(", ")", "[", "]", "-",
        "<unk>", "<s>", "</s>",
    };
    return kPunct.count(s) > 0;
}

// IMPORTANT: live_state (from PinyinContext::state()) embeds a raw WordNode* pointing
// into PinyinContext's internal Lattice. Callers MUST only pass non-null live_state
// while that PinyinContext has NOT been cleared/mutated yet! Never cache libime::State
// across PinyinContext::clear().
std::vector<std::string> compute_predictions_locked(
    FcitxImeEngine &engine,
    const libime::State *live_state,
    const std::vector<libime::HistoryBigram::WordWithCode> &words_with_code,
    const std::vector<std::string> &words,
    size_t limit) {
    std::vector<std::string> out;
    auto *pred = engine.prediction_locked();
    auto *ime = engine.ime_locked();
    if (!pred || !ime || limit == 0) return out;

    try {
        std::set<std::string> dedup;
        if (live_state && !words_with_code.empty()) {
            auto res = pred->predict(*live_state, words_with_code, limit * 3);
            for (const auto &p : res) {
                if (!is_prediction_noise(p.first) && dedup.insert(p.first).second) {
                    out.push_back(p.first);
                    if (out.size() >= limit) break;
                }
            }
        }
        if (out.size() < limit && !words.empty()) {
            auto res = pred->predict(words, limit * 3);
            for (const auto &w : res) {
                if (!is_prediction_noise(w) && dedup.insert(w).second) {
                    out.push_back(w);
                    if (out.size() >= limit) break;
                }
            }
        }
    } catch (...) {
    }
    return out;
}

std::string handle_command(FcitxImeEngine &engine, ClientSession &sess,
                           const std::string &line) {
    JsonRequest req;
    JsonParser parser(line);
    if (!parser.parse_object(req)) {
        return "{\"id\":0,\"ok\":false,\"error\":\"invalid_json\"}\n";
    }

    const long long id = req.get_int("id", 0);
    const std::string cmd = req.get_str("cmd");
    if (cmd.empty()) {
        return "{\"id\":" + std::to_string(id) + ",\"ok\":false,\"error\":\"missing_cmd\"}\n";
    }

    if (cmd == "ping") {
        auto dicts = engine.loaded_dicts();
        auto opt = engine.options();
        std::ostringstream oss;
        oss << "{\"id\":" << id
            << ",\"ok\":true"
            << ",\"engine\":\"fcitx5-libime\""
            << ",\"ready\":" << (engine.is_ready() ? "true" : "false")
            << ",\"dictCount\":" << dicts.size()
            << ",\"fuzzy\":" << (opt.fuzzy_enabled ? "true" : "false")
            << ",\"correction\":" << (opt.correction_enabled ? "true" : "false")
            << ",\"shuangpin\":" << json_escape(opt.shuangpin_scheme)
            << ",\"dicts\":[";
        for (size_t i = 0; i < dicts.size(); i++) {
            if (i) oss << ',';
            oss << json_escape(dicts[i]);
        }
        oss << "]}\n";
        return oss.str();
    }

    if (cmd == "punct") {
        std::string key = req.get_str("key");
        bool after_digit = req.get_bool("afterDigit", false);
        std::string mapped = engine.map_punct(key, after_digit, sess.punct_pair_state);
        return "{\"id\":" + std::to_string(id) + ",\"ok\":true,\"text\":" +
               json_escape(mapped) + "}\n";
    }

    if (cmd == "config") {
        RuntimeOptions opt = engine.options();
        if (auto f = req.get_bool_opt("fuzzy")) opt.fuzzy_enabled = *f;
        if (auto c = req.get_bool_opt("correction")) opt.correction_enabled = *c;
        std::string sp = req.get_str("shuangpin");
        if (!sp.empty()) opt.shuangpin_scheme = sp;
        engine.apply_options(opt);
        return "{\"id\":" + std::to_string(id) + ",\"ok\":true}\n";
    }

    if (cmd == "reload") {
        bool ok = engine.reload_dicts();
        auto dicts = engine.loaded_dicts();
        return "{\"id\":" + std::to_string(id) + ",\"ok\":" + (ok ? "true" : "false") +
               ",\"dictCount\":" + std::to_string(dicts.size()) + "}\n";
    }

    size_t limit = static_cast<size_t>(
        std::clamp<long long>(req.get_int("limit", kDefaultCandLimit), 1, kMaxCandLimit));
    size_t offset = static_cast<size_t>(std::max<long long>(req.get_int("offset", 0), 0));

    std::lock_guard<std::mutex> lk(engine.mutex());
    if (!engine.ime_locked()) {
        return "{\"id\":" + std::to_string(id) + ",\"ok\":false,\"error\":\"engine_not_ready\"}\n";
    }

    try {
        sess.ensure_context_locked();
        auto &ctx = *sess.ctx;

        if (cmd == "reset") {
            ctx.clear();
            if (req.get_bool("clearContext", false)) {
                ctx.clearContextWords();
                sess.last_words.clear();
                sess.last_words_with_code.clear();
                sess.punct_pair_state.clear();
            }
            return "{\"id\":" + std::to_string(id) + ",\"ok\":true}\n";
        }

        if (cmd == "type") {
            std::string text = req.get_str("text");
            if (!text.empty() && ctx.size() + text.size() <= 96) {
                ctx.type(text);
            }
            return serialize_context_state(id, ctx, limit, offset);
        }

        if (cmd == "set") {
            std::string text = req.get_str("text");
            ctx.clear();
            if (!text.empty()) {
                if (text.size() > 96) text.resize(96);
                ctx.type(text);
            }
            return serialize_context_state(id, ctx, limit, offset);
        }

        if (cmd == "candidates") {
            return serialize_context_state(id, ctx, limit, offset);
        }

        if (cmd == "backspace") {
            if (ctx.selectedLength() > 0) {
                ctx.cancelTill(ctx.selectedLength() - 1);
            } else if (ctx.size() > 0) {
                size_t pos = ctx.cursor();
                if (pos > 0) {
                    ctx.erase(pos - 1, pos);
                } else {
                    ctx.erase(ctx.size() - 1, ctx.size());
                }
            }
            return serialize_context_state(id, ctx, limit, offset);
        }

        if (cmd == "select") {
            long long idx_ll = req.get_int("index", 0);
            size_t predict_limit = static_cast<size_t>(
                std::clamp<long long>(req.get_int("predictLimit", kDefaultPredictLimit), 0, 50));

            const auto &cands = ctx.candidates();
            if (idx_ll < 0 || static_cast<size_t>(idx_ll) >= cands.size()) {
                return "{\"id\":" + std::to_string(id) +
                       ",\"ok\":false,\"error\":\"invalid_candidate_index\"}\n";
            }
            ctx.select(static_cast<size_t>(idx_ll));

            if (ctx.selected()) {
                std::string committed = ctx.sentence();
                auto words = ctx.selectedWords();
                auto words_with_code = ctx.selectedWordsWithPinyin();

                ctx.learn();
                engine.mark_dirty_locked();

                // Compute next-word predictions BEFORE ctx.clear() while ctx.state()'s
                // embedded Lattice WordNode* is still valid!
                libime::State live_st = ctx.state();
                auto preds = compute_predictions_locked(engine, &live_st, words_with_code,
                                                        words, predict_limit);

                sess.last_words = std::move(words);
                sess.last_words_with_code = std::move(words_with_code);

                ctx.clear();
                ctx.setContextWordsWithPinyin(sess.last_words_with_code);

                std::ostringstream oss;
                oss << "{\"id\":" << id
                    << ",\"ok\":true"
                    << ",\"done\":true"
                    << ",\"committed\":" << json_escape(committed)
                    << ",\"raw\":\"\""
                    << ",\"preedit\":\"\""
                    << ",\"selected\":\"\""
                    << ",\"predictions\":[";
                for (size_t i = 0; i < preds.size(); i++) {
                    if (i) oss << ',';
                    oss << json_escape(preds[i]);
                }
                oss << "]}\n";
                return oss.str();
            }

            // Partial selection: still composing remainder
            return serialize_context_state(id, ctx, limit, offset);
        }

        if (cmd == "predict") {
            auto it = req.arrays.find("context");
            if (it != req.arrays.end() && !it->second.empty()) {
                sess.last_words = it->second;
                sess.last_words_with_code.clear();
                ctx.setContextWords(sess.last_words);
            }
            size_t pred_limit = static_cast<size_t>(
                std::clamp<long long>(req.get_int("limit", kDefaultPredictLimit), 1, 50));
            auto preds = compute_predictions_locked(engine, nullptr, sess.last_words_with_code,
                                                    sess.last_words, pred_limit);

            std::ostringstream oss;
            oss << "{\"id\":" << id << ",\"ok\":true,\"predictions\":[";
            for (size_t i = 0; i < preds.size(); i++) {
                if (i) oss << ',';
                oss << json_escape(preds[i]);
            }
            oss << "]}\n";
            return oss.str();
        }

        if (cmd == "learn") {
            std::string py = req.get_str("pinyin");
            std::string word = req.get_str("word");
            if (!py.empty() && !word.empty()) {
                engine.ime_locked()->dict()->addWord(libime::PinyinDictionary::UserDict, py, word);
                engine.mark_dirty_locked();
            }
            return "{\"id\":" + std::to_string(id) + ",\"ok\":true}\n";
        }
    } catch (const std::exception &e) {
        return "{\"id\":" + std::to_string(id) + ",\"ok\":false,\"error\":" +
               json_escape(e.what()) + "}\n";
    }

    return "{\"id\":" + std::to_string(id) + ",\"ok\":false,\"error\":\"unknown_cmd\"}\n";
}

bool write_all(int fd, std::string_view data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

struct ClientTracker {
    std::mutex mu;
    std::condition_variable cv;
    std::set<int> fds;
    int active = 0;

    bool try_register(int fd) {
        std::lock_guard<std::mutex> lk(mu);
        if (active >= kMaxClients) return false;
        fds.insert(fd);
        active++;
        return true;
    }

    void unregister(int fd) {
        std::lock_guard<std::mutex> lk(mu);
        fds.erase(fd);
        active--;
        if (active <= 0) {
            cv.notify_all();
        }
    }

    void shutdown_and_wait_all() {
        std::unique_lock<std::mutex> lk(mu);
        for (int fd : fds) {
            shutdown(fd, SHUT_RDWR);
        }
        cv.wait(lk, [&]() { return active <= 0; });
    }
};

void serve_client(int fd, FcitxImeEngine *engine, ClientTracker *tracker) {
    struct timeval tv{};
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    {
        ClientSession sess(engine);
        std::string buf;
        buf.reserve(4096);
        char tmp[4096];

        while (!g_stop.load()) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int pr = poll(&pfd, 1, 1000);
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pfd.revents & (POLLERR | POLLNVAL)) {
                break;
            }
            ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            buf.append(tmp, static_cast<size_t>(n));
            if (buf.size() > kMaxLineBytes * 2) {
                break;
            }
            size_t nl;
            while ((nl = buf.find('\n')) != std::string::npos) {
                std::string line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                std::string reply = handle_command(*engine, sess, line);
                if (!write_all(fd, reply)) {
                    goto done;
                }
            }
        }
    done:;
    } // ~ClientSession() runs here (under engine->mutex()) BEFORE unregistering!

    close(fd);
    tracker->unregister(fd);
}

int open_listen_socket(const std::string &path) {
    fs::path p(path);
    std::error_code ec;
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
    }
    unlink(path.c_str());

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        std::perror("socket");
        return -1;
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "robot-fcitx-ime: socket path too long: %s\n", path.c_str());
        close(fd);
        return -1;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    mode_t old_umask = umask(0);
    int rc = bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
    umask(old_umask);
    if (rc < 0) {
        std::perror("bind");
        close(fd);
        return -1;
    }
    chmod(path.c_str(), 0666);

    if (listen(fd, 16) < 0) {
        std::perror("listen");
        close(fd);
        return -1;
    }
    return fd;
}

void print_usage(const char *argv0) {
    std::fprintf(stderr,
                 "Usage: %s [--socket PATH] [--user-dir DIR] [--dict-dir DIR] [--lm PATH] [--sys-dict PATH]\n",
                 argv0);
}

} // namespace

int main(int argc, char **argv) {
    EngineConfig cfg;

    const char *env_dir = std::getenv("ROBOT_BRIDGE_DIR");
    if (env_dir && env_dir[0]) {
        cfg.socket_path = std::string(env_dir) + "/ime.sock";
    }

    const char *xdg_data = std::getenv("XDG_DATA_HOME");
    const char *home = std::getenv("HOME");
    if (xdg_data && xdg_data[0]) {
        cfg.user_dir = std::string(xdg_data) + "/fcitx5/pinyin";
    } else if (home && home[0]) {
        cfg.user_dir = std::string(home) + "/.local/share/fcitx5/pinyin";
    }

    cfg.extra_dict_dirs.push_back("/usr/share/fcitx5/pinyin/dictionaries");
    if (!cfg.user_dir.empty()) {
        cfg.extra_dict_dirs.push_back(cfg.user_dir + "/dictionaries");
    }

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if ((arg == "--socket" || arg == "-s") && i + 1 < argc) {
            cfg.socket_path = argv[++i];
        } else if (arg == "--user-dir" && i + 1 < argc) {
            cfg.user_dir = argv[++i];
            cfg.extra_dict_dirs.push_back(cfg.user_dir + "/dictionaries");
        } else if (arg == "--dict-dir" && i + 1 < argc) {
            cfg.extra_dict_dirs.push_back(argv[++i]);
        } else if (arg == "--lm" && i + 1 < argc) {
            cfg.lm_path = argv[++i];
        } else if (arg == "--sys-dict" && i + 1 < argc) {
            cfg.sys_dict_path = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", arg.c_str());
            print_usage(argv[0]);
            return 2;
        }
    }

    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    FcitxImeEngine engine(cfg);
    if (!engine.init()) {
        return 1;
    }

    int listen_fd = open_listen_socket(cfg.socket_path);
    if (listen_fd < 0) {
        return 1;
    }
    g_listen_fd.store(listen_fd);

    sd_notify(0, "READY=1");
    std::fprintf(stderr, "robot-fcitx-ime: listening on %s\n", cfg.socket_path.c_str());

    ClientTracker tracker;
    std::thread saver_thread([&]() {
        while (!g_stop.load()) {
            for (int i = 0; i < 5 && !g_stop.load(); i++) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            if (!g_stop.load()) {
                engine.maybe_save_periodic();
            }
        }
    });

    while (!g_stop.load()) {
        struct pollfd pfd{};
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, 1000);
        if (pr <= 0) continue;

        int cfd = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            if (g_stop.load()) break;
            continue;
        }
        if (!tracker.try_register(cfd)) {
            close(cfd);
            continue;
        }
        std::thread(serve_client, cfd, &engine, &tracker).detach();
    }

    sd_notify(0, "STOPPING=1");
    g_listen_fd.store(-1);
    close(listen_fd);
    unlink(cfg.socket_path.c_str());

    // Wait for all client threads to exit before destroying engine on stack
    tracker.shutdown_and_wait_all();
    if (saver_thread.joinable()) saver_thread.join();
    engine.save_now();
    return 0;
}
