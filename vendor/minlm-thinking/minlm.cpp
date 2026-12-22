#include <tuple>
#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace minlm {

    using namespace std::string_view_literals;
    namespace fs = std::filesystem;
    using Floats = std::vector<float>;
    using Tokens = std::vector<int>;

    [[noreturn]] void fail(const std::string &message) { throw std::runtime_error(message); }

    void check(bool condition, const std::string &message) {
        if (!condition) fail(message);
    }

    void append_utf8(std::string &out, uint32_t c) {
        if (c <= 0x7f) {
            out.push_back(static_cast<char>(c));
            return;
        }
        int bytes = c <= 0x7ff ? 2 : c <= 0xffff ? 3
                                                 : 4;
        out.push_back(static_cast<char>((0xf00u >> bytes & 0xffu) | (c >> (6 * (bytes - 1)))));
        while (--bytes > 0) out.push_back(static_cast<char>(0x80 | (c >> (6 * (bytes - 1)) & 63)));
    }

    int utf8_continuations(unsigned first) {
        if (first >= 0xc2 && first <= 0xdf) return 1;
        if (first >= 0xe0 && first <= 0xef) return 2;
        return first >= 0xf0 && first <= 0xf4 ? 3 : 0;
    }

    uint32_t next_utf8(std::string_view s, size_t &i) {
        unsigned first = static_cast<unsigned char>(s[i++]);
        if (first < 128) return first;
        int rest = utf8_continuations(first);
        if (rest == 0 || s.size() - i < static_cast<size_t>(rest)) return 0xfffd;
        uint32_t c = first & (0x7f >> (rest + 1));
        for (int k = 0; k < rest; ++k) {
            unsigned byte = static_cast<unsigned char>(s[i + k]);
            if ((byte & 0xc0) != 0x80) return 0xfffd;
            c = (c << 6) | (byte & 63);
        }
        if (c < std::array{0u, 0x80u, 0x800u, 0x10000u}[rest] ||
            c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff))
            return 0xfffd;
        i += rest;
        return c;
    }

    struct Number {
        std::string text;
    };

    struct Json {
        using Object = std::unordered_map<std::string, Json>;
        using Array = std::vector<Json>;
        std::variant<std::nullptr_t, bool, Number, std::string, Object, Array> value;
        const Object &object() const { return std::get<Object>(value); }
        const Array &array() const { return std::get<Array>(value); }
        const std::string &string() const { return std::get<std::string>(value); }
        bool boolean() const { return std::get<bool>(value); }
        const Json *find(const std::string &key) const {
            auto it = object().find(key);
            return it == object().end() ? nullptr : &it->second;
        }
        const Json &at(const std::string &key) const {
            auto *item = find(key);
            if (!item) fail("Missing JSON field " + key);
            return *item;
        }
        uint64_t integer() const {
            const auto &s = std::get<Number>(value).text;
            uint64_t n = 0;
            auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n);
            check(error == std::errc{} && end == s.data() + s.size(), "Invalid JSON integer");
            return n;
        }
        float real() const {
            const auto &s = std::get<Number>(value).text;
            return std::stof(s);
        }
    };

    class JsonParser {
        std::string_view text_;
        size_t pos_ = 0;
        [[noreturn]] void invalid() const { fail("Invalid JSON at byte " + std::to_string(pos_)); }
        char peek() const { return pos_ < text_.size() ? text_[pos_] : '\0'; }
        bool take(char c) {
            if (pos_ == text_.size() || peek() != c) return false;
            ++pos_;
            return true;
        }
        void expect(char c) {
            if (!take(c)) invalid();
        }
        void whitespace() {
            while (peek() == ' ' || peek() == '\n' || peek() == '\r' || peek() == '\t') ++pos_;
        }
        void literal(std::string_view word) {
            if (text_.substr(pos_, word.size()) != word) invalid();
            pos_ += word.size();
        }
        uint32_t hex() {
            uint32_t result = 0;
            for (int i = 0; i < 4; ++i) {
                char c = peek();
                unsigned digit;
                if (c >= '0' && c <= '9') digit = c - '0';
                else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
                else invalid();
                result = result * 16 + digit;
                ++pos_;
            }
            return result;
        }
        std::string string() {
            expect('"');
            std::string result;
            while (!take('"')) {
                unsigned c = static_cast<unsigned char>(peek());
                if (c < 32) invalid();
                ++pos_;
                if (c != '\\') {
                    result.push_back(static_cast<char>(c));
                    continue;
                }
                constexpr auto escapes = "\"\\/bfnrt"sv;
                constexpr auto decoded = "\"\\/\b\f\n\r\t"sv;
                char escape = peek();
                ++pos_;
                if (auto index = escapes.find(escape); index != escapes.npos) {
                    result += decoded[index];
                } else {
                    if (escape != 'u') invalid();
                    uint32_t code = hex();
                    if (code >= 0xd800 && code <= 0xdbff) {
                        literal("\\u");
                        auto low = hex();
                        if (low < 0xdc00 || low > 0xdfff) invalid();
                        code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
                    } else if (code >= 0xdc00 && code <= 0xdfff) {
                        invalid();
                    }
                    append_utf8(result, code);
                }
            }
            return result;
        }
        void digits() {
            size_t start = pos_;
            while (peek() >= '0' && peek() <= '9') ++pos_;
            if (pos_ == start) invalid();
        }
        void parse_elements(char close, auto read_element) {
            whitespace();
            if (take(close)) return;
            do {
                read_element();
                whitespace();
            } while (take(','));
            expect(close);
        }
        Json parse_value(unsigned depth) {
            if (depth > 64) invalid();
            whitespace();
            if (peek() == '"') return {string()};
            if (take('{')) {
                Json::Object object;
                parse_elements('}', [&] {
                    whitespace();
                    auto key = string();
                    whitespace();
                    expect(':');
                    if (!object.emplace(std::move(key), parse_value(depth + 1)).second) invalid();
                });
                return {std::move(object)};
            }
            if (take('[')) {
                Json::Array array;
                parse_elements(']', [&] { array.push_back(parse_value(depth + 1)); });
                return {std::move(array)};
            }
            switch (peek()) {
            case 't': literal("true"); return {true};
            case 'f': literal("false"); return {false};
            case 'n': literal("null"); return {nullptr};
            }
            size_t start = pos_;
            take('-');
            if (!take('0')) digits();
            if (take('.')) digits();
            if (take('e') || take('E')) {
                if (!take('+')) take('-');
                digits();
            }
            return {Number{std::string(text_.substr(start, pos_ - start))}};
        }

    public:
        explicit JsonParser(std::string_view text) : text_(text) {}
        Json parse() {
            auto result = parse_value(0);
            whitespace();
            if (pos_ != text_.size()) invalid();
            return result;
        }
    };

    std::ifstream open_file(const fs::path &path) {
        std::ifstream file(path, std::ios::binary);
        if (!file) fail("Cannot open " + path.string());
        return file;
    }

    Json read_json(const fs::path &path) {
        auto file = open_file(path);
        const std::string text{std::istreambuf_iterator<char>(file), {}};
        return JsonParser(text).parse();
    }

    std::string normalize_nfc(std::string_view text);
    uint32_t unicode_category(uint32_t cp);

    bool unicode_mark(uint32_t cp);

    bool is_space(uint32_t c) {
        return (c >= 9 && c <= 13) || c == 0x20 || c == 0x85 || c == 0xa0 || c == 0x1680 ||
               (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f ||
               c == 0x205f || c == 0x3000;
    }

    struct Rune {
        uint32_t cp;
        size_t start;
        uint32_t category;
        bool letter() const { return category == 1; }
        bool number() const { return category == 2; }
        bool space() const { return is_space(cp); }
        bool newline() const { return cp == '\r' || cp == '\n'; }
        bool punctuation() const { return !space() && category == 0; }
    };

    size_t split_end(std::span<const Rune> runes, size_t first, bool gpt2, bool combine_marks) {
        size_t end = first;
        if (runes[first].cp == '\'') {
            for (auto suffix : {"s"sv, "t"sv, "re"sv, "ve"sv, "m"sv, "ll"sv, "d"sv}) {
                if (runes.size() - first <= suffix.size()) continue;
                size_t matched = 0;
                for (char c : suffix) {
                    uint32_t actual = runes[first + 1 + matched].cp;
                    if (!gpt2 && actual >= 'A' && actual <= 'Z') actual += 'a' - 'A';
                    if (actual != static_cast<uint32_t>(c) && !(!gpt2 && c == 's' && actual == 0x17f)) break;
                    ++matched;
                }
                if (matched == suffix.size()) return first + 1 + matched;
            }
        }
        if (gpt2 ? runes[first].cp == ' ' : !runes[first].newline() && runes[first].category == 0) ++end;
        size_t letters = end;
        while (end < runes.size() && (runes[end].letter() || (combine_marks && unicode_mark(runes[end].cp)))) ++end;
        if (end > letters) return end;
        if (gpt2) {
            end = letters;
            while (end < runes.size() && runes[end].number()) ++end;
            if (end > letters) return end;
        } else if (runes[first].number()) {
            return first + 1;
        }
        end = first + (runes[first].cp == ' ');
        size_t punctuation = end;
        while (end < runes.size() && runes[end].punctuation() && (!combine_marks || !unicode_mark(runes[end].cp)))
            ++end;
        if (end > punctuation) {
            while (!gpt2 && end < runes.size() && runes[end].newline()) ++end;
            return end;
        }
        end = first;
        size_t last_newline = first;
        while (end < runes.size() && runes[end].space()) {
            if (runes[end].newline()) last_newline = end + 1;
            ++end;
        }
        if (!gpt2 && last_newline > first) return last_newline;
        if (end == runes.size() || end == first + 1) return end;
        if (end > first) return end - 1;
        return first + 1;
    }

    uint64_t pair_key(int first, int second) {
        return (uint64_t{static_cast<uint32_t>(first)} << 32) | static_cast<uint32_t>(second);
    }

    bool tool_xml_marker(std::string_view text) {
        return text == "<function" || text == "</function>" || text == "<param" || text == "</param>" ||
               text == "<tool_response>" || text == "</tool_response>" || text == "<tools>" || text == "</tools>";
    }

    class Tokenizer {
        struct Merge {
            size_t rank;
            int token;
        };
        struct AddedToken {
            std::string text;
            int id;
            bool special;
        };
        std::array<int, 256> bytes_{};
        std::vector<std::string> decoded_;
        std::vector<bool> known_;
        std::unordered_map<uint64_t, Merge> merges_;
        std::vector<AddedToken> added_;
        std::unordered_map<std::string, int> special_;
        std::unordered_map<int, std::string> tool_markers_;
        bool combine_marks_ = false, split_number_triplets_ = false;
        bool gpt2_, nfc_;
        bool has_ordinary_added_ = false;
        void bpe(std::string_view piece, Tokens &output) const {
            Tokens ids;
            ids.reserve(piece.size());
            for (unsigned char c : piece) ids.push_back(bytes_[c]);
            while (ids.size() > 1) {
                const Merge *best = nullptr;
                uint64_t best_pair = 0;
                for (size_t i = 1; i < ids.size(); ++i) {
                    auto key = pair_key(ids[i - 1], ids[i]);
                    auto it = merges_.find(key);
                    if (it != merges_.end() && (!best || it->second.rank < best->rank)) {
                        best = &it->second;
                        best_pair = key;
                    }
                }
                if (!best) break;
                size_t used = 0;
                for (size_t i = 0; i < ids.size(); ++i) {
                    if (i + 1 < ids.size() && pair_key(ids[i], ids[i + 1]) == best_pair) {
                        ids[used++] = best->token;
                        ++i;
                    } else
                        ids[used++] = ids[i];
                }
                ids.resize(used);
            }
            output.insert(output.end(), ids.begin(), ids.end());
        }
        void encode_plain(std::string_view text, Tokens &output) const {
            auto normalized = nfc_ ? normalize_nfc(text) : std::string(text);
            std::vector<Rune> runes;
            for (size_t i = 0; i < normalized.size();) {
                size_t start = i;
                auto cp = next_utf8(normalized, i);
                runes.push_back({cp, start, unicode_category(cp)});
            }
            auto emit = [&](size_t first, size_t end) {
                size_t byte_end = end == runes.size() ? normalized.size() : runes[end].start;
                bpe(std::string_view(normalized).substr(runes[first].start, byte_end - runes[first].start), output);
            };
            for (size_t first = 0; first < runes.size();) {
                size_t limit = runes.size();
                if (split_number_triplets_) {
                    if (runes[first].number()) {
                        size_t end = first + 1;
                        while (end < runes.size() && end - first < 3 && runes[end].number()) ++end;
                        emit(first, end);
                        first = end;
                        continue;
                    }
                    limit = first + 1;
                    while (limit < runes.size() && !runes[limit].number()) ++limit;
                }
                auto segment = std::span(runes).first(limit);
                while (first < limit) {
                    size_t end = split_end(segment, first, gpt2_, combine_marks_);
                    emit(first, end);
                    first = end;
                }
            }
        }

    public:
        explicit Tokenizer(const fs::path &path, size_t vocabulary_size)
            : decoded_(vocabulary_size), known_(vocabulary_size, false) {
            auto json = read_json(path);
            const auto &model = json.at("model");
            const auto &normalizer = json.at("normalizer");
            nfc_ = !std::holds_alternative<std::nullptr_t>(normalizer.value);
            check(model.at("type").string() == "BPE" && (!nfc_ || normalizer.at("type").string() == "NFC"),
                  "Expected a byte-level BPE tokenizer with optional NFC");
            const auto &pre = json.at("pre_tokenizer");
            const auto &type = pre.at("type").string();
            check(type == "Sequence" || type == "ByteLevel", "Unsupported pre-tokenizer");
            gpt2_ = type == "ByteLevel";
            if (!gpt2_) {
                const auto &stages = pre.at("pretokenizers").array();
                check(!stages.empty(), "Missing pre-tokenizer stages");
                const auto &pattern = stages.front().at("pattern").at("Regex").string();
                split_number_triplets_ = pattern == "\\p{N}{1,3}";
                if (split_number_triplets_)
                    check(stages.size() == 3 && stages[1].at("type").string() == "Split" &&
                              stages[2].at("type").string() == "ByteLevel",
                          "Unsupported number-splitting pre-tokenizer");
                const auto &main_pattern = stages[split_number_triplets_ ? 1 : 0].at("pattern").at("Regex").string();
                combine_marks_ = main_pattern.find("\\p{M}") != std::string::npos;
            }
            const auto &vocab = model.at("vocab");
            std::array<int, 512> reverse;
            reverse.fill(-1);
            bytes_.fill(-1);
            uint32_t next = 256;
            for (uint32_t byte = 0; byte < 256; ++byte) {
                uint32_t cp = byte;
                if (!(byte >= 33 && byte <= 126) && !(byte >= 161 && byte <= 172) &&
                    !(byte >= 174 && byte <= 255))
                    cp = next++;
                reverse[cp] = static_cast<int>(byte);
                std::string encoded;
                append_utf8(encoded, cp);
                if (const auto *token = vocab.find(encoded)) {
                    auto id = token->integer();
                    check(id < decoded_.size(), "Invalid byte-level vocabulary ID");
                    bytes_[byte] = static_cast<int>(id);
                } else {
                    check((byte >= 0xc0 && byte <= 0xc1) || byte >= 0xf5, "Missing UTF-8 byte in vocabulary");
                }
            }
            for (const auto &[encoded, value] : vocab.object()) {
                auto id = value.integer();
                check(id < decoded_.size() && !known_[id], "Invalid vocabulary ID");
                known_[id] = true;
                for (size_t i = 0; i < encoded.size();) {
                    auto cp = next_utf8(encoded, i);
                    check(cp < reverse.size() && reverse[cp] >= 0, "Invalid byte-level vocabulary");
                    decoded_[id].push_back(static_cast<char>(reverse[cp]));
                }
            }
            size_t rank = 0;
            for (const auto &entry : model.at("merges").array()) {
                std::string first, second;
                if (auto *line = std::get_if<std::string>(&entry.value)) {
                    size_t split = line->find(' ');
                    check(split != std::string::npos, "Invalid BPE merge");
                    first = line->substr(0, split);
                    second = line->substr(split + 1);
                } else {
                    check(entry.array().size() == 2, "Invalid BPE merge");
                    first = entry.array()[0].string();
                    second = entry.array()[1].string();
                }
                int a = static_cast<int>(vocab.at(first).integer());
                int b = static_cast<int>(vocab.at(second).integer());
                int token = static_cast<int>(vocab.at(first + second).integer());
                merges_.emplace(pair_key(a, b), Merge{rank++, token});
            }
            for (const auto &entry : json.at("added_tokens").array()) {
                auto id = entry.at("id").integer();
                auto content = entry.at("content").string();
                check(id < decoded_.size() && !content.empty(), "Invalid added token");
                known_[id] = true;
                bool special = entry.at("special").boolean();
                decoded_[id] = special && content != "<think>" && content != "</think>" ? "" : content;
                if (special) {
                    special_.emplace(content, static_cast<int>(id));
                    if (tool_xml_marker(content)) tool_markers_.emplace(static_cast<int>(id), content);
                } else
                    has_ordinary_added_ = true;
                added_.push_back({std::move(content), static_cast<int>(id), special});
            }
        }
        int special(const std::string &text) const { return special_.at(text); }
        const std::string &decode(int id) const { return decoded_.at(id); }
        const std::string &decode_tool(int id) const {
            auto marker = tool_markers_.find(id);
            return marker == tool_markers_.end() ? decode(id) : marker->second;
        }
        const std::vector<bool> &known() const { return known_; }
        Tokens encode(std::string_view text, bool allow_special = false, bool tool_xml = false) const {
            Tokens result;
            if (!allow_special && !tool_xml && !has_ordinary_added_) {
                encode_plain(text, result);
                return result;
            }
            while (!text.empty()) {
                size_t first = std::string_view::npos;
                const AddedToken *match = nullptr;
                for (const auto &token : added_) {
                    if (!allow_special && token.special && !(tool_xml && tool_xml_marker(token.text))) continue;
                    size_t at = text.find(token.text);
                    if (at < first || (at == first && match && token.text.size() > match->text.size())) {
                        first = at;
                        match = &token;
                    }
                }
                encode_plain(text.substr(0, first), result);
                if (!match) break;
                result.push_back(match->id);
                text.remove_prefix(first + match->text.size());
            }
            return result;
        }
    };

    enum class Architecture { qwen3, olmoe, minicpmv, minicpm5 };

    struct Config {
        Architecture architecture;
        size_t hidden, intermediate, layers, heads, kv_heads, head_dim, vocab, context;
        size_t experts = 0, experts_per_token = 0;
        size_t linear_k_heads = 0, linear_v_heads = 0, linear_k_dim = 0, linear_v_dim = 0, conv_width = 0;
        size_t rotary_dim = 0, kv_layers = 0;
        std::vector<bool> linear_layers;
        int eos_token = -1, bos_token = -1;
        Tokens eos_tokens;
        float epsilon, theta;
        bool tied, normalize_router_weights = false;
        explicit Config(const Json &root) {
            const auto &type = root.at("model_type").string();
            check(type == "qwen3" || type == "olmoe" || type == "minicpmv4_7" || type == "llama", "Unsupported model type " + type);
            architecture = type == "minicpmv4_7" ? Architecture::minicpmv :
                           type == "qwen3" ? Architecture::qwen3 :
                           type == "llama" ? Architecture::minicpm5 : Architecture::olmoe;
            const auto &json = architecture == Architecture::minicpmv ? root.at("text_config") : root;
            const auto *rope_scaling = json.find("rope_scaling");
            const auto *attention_bias = json.find("attention_bias");
            const auto *mlp_bias = json.find("mlp_bias");
            check(json.at("hidden_act").string() == "silu" &&
                      (!attention_bias || !attention_bias->boolean()) && (!mlp_bias || !mlp_bias->boolean()) &&
                      (!rope_scaling || std::holds_alternative<std::nullptr_t>(rope_scaling->value)),
                  "Expected bias-free attention, SiLU and standard RoPE");
            if (const auto *sliding = json.find("use_sliding_window"))
                check(!sliding->boolean(), "Sliding window attention is unsupported");
            if (const auto *clip = json.find("clip_qkv"))
                check(std::holds_alternative<std::nullptr_t>(clip->value), "QKV clipping is unsupported");
            auto size = [&](const char *name) {
                auto n = json.at(name).integer();
                check(n > 0 && n <= 1'000'000, std::string("Invalid model dimension ") + name);
                return static_cast<size_t>(n);
            };
            hidden = size("hidden_size");
            intermediate = size("intermediate_size");
            layers = size("num_hidden_layers");
            heads = size("num_attention_heads");
            kv_heads = size("num_key_value_heads");
            if (architecture == Architecture::olmoe) {
                check(hidden % heads == 0, "OLMoE hidden size must be divisible by its attention head count");
                head_dim = hidden / heads;
                experts = size("num_experts");
                experts_per_token = size("num_experts_per_tok");
                check(experts_per_token <= experts, "Invalid OLMoE expert count");
                normalize_router_weights = json.at("norm_topk_prob").boolean();
            } else {
                head_dim = size("head_dim");
            }
            vocab = size("vocab_size");
            if (architecture == Architecture::olmoe) {
                auto eos = json.at("eos_token_id").integer();
                check(eos < vocab, "Invalid OLMoE end-of-sequence token");
                eos_token = static_cast<int>(eos);
            }
            if (architecture == Architecture::minicpm5) {
                auto id = [&](const Json &value) {
                    auto n = value.integer();
                    check(n < vocab, "MiniCPM5 special token ID out of range");
                    return static_cast<int>(n);
                };
                bos_token = id(json.at("bos_token_id"));
                for (const auto &stop : json.at("eos_token_id").array()) eos_tokens.push_back(id(stop));
                check(!eos_tokens.empty(), "MiniCPM5 requires stopping token IDs");
            }
            context = size("max_position_embeddings");
            epsilon = json.at("rms_norm_eps").real();
            rotary_dim = head_dim;
            kv_layers = layers;
            if (architecture == Architecture::minicpmv) {
                check(json.at("model_type").string() == "qwen3_5_text" && json.at("attn_output_gate").boolean(),
                      "Unsupported MiniCPM-V text backbone");
                const auto &rope = json.at("rope_parameters");
                check(rope.at("rope_type").string() == "default", "Unsupported MiniCPM-V RoPE scaling");
                auto fraction = rope.at("partial_rotary_factor").real();
                check(fraction > 0 && fraction <= 1, "Invalid MiniCPM-V rotary factor");
                rotary_dim = static_cast<size_t>(head_dim * fraction);
                check(rotary_dim > 0 && rotary_dim % 2 == 0, "Invalid MiniCPM-V rotary dimensions");
                theta = rope.at("rope_theta").real();
                linear_k_heads = size("linear_num_key_heads");
                linear_v_heads = size("linear_num_value_heads");
                linear_k_dim = size("linear_key_head_dim");
                linear_v_dim = size("linear_value_head_dim");
                conv_width = size("linear_conv_kernel_dim");
                check(linear_v_heads % linear_k_heads == 0 &&
                      std::max({linear_k_heads, linear_v_heads, linear_k_dim, linear_v_dim, conv_width}) <= 1024,
                      "Invalid MiniCPM-V linear attention dimensions");
                for (const auto &layer : json.at("layer_types").array()) {
                    const auto &kind = layer.string();
                    check(kind == "linear_attention" || kind == "full_attention", "Unsupported decoder layer " + kind);
                    linear_layers.push_back(kind == "linear_attention");
                }
                check(linear_layers.size() == layers, "Incorrect MiniCPM-V layer count");
                kv_layers = static_cast<size_t>(std::count(linear_layers.begin(), linear_layers.end(), false));
                check(kv_layers > 0, "MiniCPM-V requires full attention layers");
            } else {
                theta = json.at("rope_theta").real();
            }
            tied = json.at("tie_word_embeddings").boolean();
            check(heads % kv_heads == 0 && head_dim % 2 == 0 &&
                      std::isfinite(epsilon) && epsilon > 0 && std::isfinite(theta) && theta > 0,
                  "Invalid attention configuration");
        }
    };

    float bf16_float(uint16_t bits) {
        return std::bit_cast<float>(static_cast<uint32_t>(bits) << 16);
    }

    constexpr std::string_view int8_format = "minlm-rowwise-int8-v1";

    std::string scale_name(const std::string &name) { return name + ".minlm_scale"; }

    struct Weight {
        size_t columns = 0;
        size_t rows = 0;
        std::vector<uint16_t> bf16;
        Floats fp32;
        std::vector<int8_t> int8;
        Floats scales;
        float at(size_t i) const {
            if (!int8.empty()) return int8[i] * scales[i / columns];
            return bf16.empty() ? fp32[i] : bf16_float(bf16[i]);
        }
    };

    class SafeTensors {
        std::ifstream file_;
        Json directory_;
        uint64_t data_start_, data_size_;
        void read(char *destination, size_t size) {
            check(size <= static_cast<size_t>(std::numeric_limits<std::streamsize>::max()), "Weight read is too large");
            if (!file_.read(destination, static_cast<std::streamsize>(size))) fail("Truncated SafeTensors file");
        }
        template <class UInt>
        void read_words(std::span<UInt> words) {
            read(reinterpret_cast<char *>(words.data()), words.size_bytes());
            if constexpr (std::endian::native != std::endian::little) {
                for (auto &word : words) {
                    auto *bytes = reinterpret_cast<unsigned char *>(&word);
                    std::reverse(bytes, bytes + sizeof(UInt));
                }
            }
        }

        template <class T>
        void read_values(std::vector<T> &values, size_t count) {
            values.resize(count);
            read_words(std::span(values));
        }

    public:
        explicit SafeTensors(const fs::path &path) : file_(open_file(path)) {
            std::array<unsigned char, 8> prefix;
            read(reinterpret_cast<char *>(prefix.data()), prefix.size());
            uint64_t size = 0;
            for (size_t i = 0; i < prefix.size(); ++i)
                size |= uint64_t{prefix[i]} << (8 * i);
            auto file_size = fs::file_size(path);
            check(size <= 100'000'000 && size + 8 <= file_size, "Invalid SafeTensors header size");
            data_start_ = size + 8;
            data_size_ = file_size - data_start_;
            std::string header(static_cast<size_t>(size), '\0');
            read(header.data(), header.size());
            directory_ = JsonParser(header).parse();
        }
        const Json::Object &tensors() const { return directory_.object(); }
        Weight load_weight(const std::string &name, size_t rows, size_t columns = 0, bool depthwise = false, size_t patch = 0) {
            const auto &tensor = directory_.at(name);
            const auto &shape = tensor.at("shape").array();
            check(shape.size() == (patch ? 4u : depthwise ? 3u : columns ? 2u : 1u) && shape[0].integer() == rows &&
                      (patch ? shape[1].integer() == 3 && shape[2].integer() == patch && shape[3].integer() == patch : depthwise ? shape[1].integer() == 1 && shape[2].integer() == columns :
                                   !columns || shape[1].integer() == columns),
                  "Unexpected shape for " + name);
            const auto &offsets = tensor.at("data_offsets").array();
            const auto &dtype = tensor.at("dtype").string();
            check(offsets.size() == 2 && (dtype == "BF16" || dtype == "F32" || dtype == "I8"),
                  "Unsupported tensor format for " + name);
            auto first = offsets[0].integer();
            auto last = offsets[1].integer();
            uint64_t count = uint64_t{rows} * (columns ? columns : 1);
            size_t item_size = dtype == "I8" ? 1 : dtype == "BF16" ? 2
                                                                   : 4;
            check(last >= first && last <= data_size_ && count == (last - first) / item_size &&
                      (last - first) % item_size == 0 &&
                      count <= std::numeric_limits<size_t>::max() / item_size &&
                      first + data_start_ <= static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()),
                  "Invalid data offsets for " + name);
            file_.seekg(static_cast<std::streamoff>(first + data_start_));
            check(static_cast<bool>(file_), "Cannot seek to tensor " + name);
            Weight result;
            result.rows = rows;
            result.columns = columns;
            if (dtype == "I8") {
                const auto *metadata = directory_.find("__metadata__");
                const auto *format = metadata ? metadata->find("minlm_quantization") : nullptr;
                check(columns != 0 && format && format->string() == int8_format, "Unsupported INT8 layout for " + name);
                read_values(result.int8, static_cast<size_t>(count));
                auto scale = load_weight(scale_name(name), rows);
                check(scale.fp32.size() == rows &&
                          std::all_of(scale.fp32.begin(), scale.fp32.end(),
                                      [](float value)
                                      { return std::isfinite(value) && value >= 0; }),
                      "Invalid INT8 scales for " + name);
                result.scales = std::move(scale.fp32);
            } else if (dtype == "BF16") {
                read_values(result.bf16, static_cast<size_t>(count));
            } else {
                static_assert(sizeof(float) == sizeof(uint32_t) && std::numeric_limits<float>::is_iec559);
                read_values(result.fp32, static_cast<size_t>(count));
            }
            return result;
        }
    };

    const std::string &checked_shard_name(const std::string &name) {
        fs::path path(name);
        check(!path.has_root_path() && !path.has_parent_path() && path.extension() == ".safetensors",
              "Invalid SafeTensors shard filename " + name);
        return name;
    }

    class ModelWeights {
        fs::path directory_;
        std::optional<Json> index_;
        std::unordered_map<std::string, SafeTensors> shards_;

    public:
        explicit ModelWeights(fs::path directory) : directory_(std::move(directory)) {
            auto index = directory_ / "model.safetensors.index.json";
            if (fs::exists(index)) index_ = read_json(index);
        }
        Weight load_weight(const std::string &name, size_t rows, size_t columns = 0, bool depthwise = false, size_t patch = 0) {
            std::string shard = "model.safetensors";
            if (index_) shard = checked_shard_name(index_->at("weight_map").at(name).string());
            auto it = shards_.find(shard);
            if (it == shards_.end()) it = shards_.try_emplace(shard, directory_ / shard).first;
            return it->second.load_weight(name, rows, columns, depthwise, patch);
        }
    };

    class Workers {
        std::mutex mutex_;
        std::condition_variable ready_, done_;
        std::vector<std::thread> threads_;
        std::function<void(size_t)> job_;
        size_t generation_ = 0, pending_ = 0, lanes_;
        bool stopped_ = false;
        void loop(size_t lane) {
            std::unique_lock lock(mutex_);
            size_t seen = 0;
            while (true) {
                ready_.wait(lock, [&] { return seen != generation_ || stopped_; });
                if (stopped_) return;
                seen = generation_;
                lock.unlock();
                job_(lane);
                lock.lock();
                if (--pending_ == 0) done_.notify_one();
            }
        }
        void stop() {
            {
                std::lock_guard lock(mutex_);
                stopped_ = true;
            }
            ready_.notify_all();
            for (auto &thread : threads_) thread.join();
        }

    public:
        explicit Workers(size_t lanes) : lanes_(lanes) {
            threads_.reserve(lanes - 1);
            try {
                for (size_t i = 1; i < lanes; ++i)
                    threads_.emplace_back([this, i] { loop(i); });
            } catch (...) {
                stop();
                throw;
            }
        }
        ~Workers() { stop(); }
        Workers(const Workers &) = delete;
        Workers &operator=(const Workers &) = delete;
        template <class Work>
        void rows(size_t count, Work work) {
            if (lanes_ == 1 || count < 2) {
                work(0, count);
                return;
            } {
                std::lock_guard lock(mutex_);
                job_ = [&, count](size_t lane)
                { work(count * lane / lanes_, count * (lane + 1) / lanes_); };
                pending_ = threads_.size();
                ++generation_;
            }
            ready_.notify_all();
            job_(0);
            std::unique_lock lock(mutex_);
            done_.wait(lock, [&] { return pending_ == 0; });
            job_ = {};
        }
    };

    class BlockManager {
    public:
        static constexpr size_t page_tokens = 16;
        static constexpr size_t missing = std::numeric_limits<size_t>::max();
        static size_t pages_for(size_t tokens) { return (tokens + page_tokens - 1) / page_tokens; }

    private:
        struct Prefix {
            uint64_t parent;
            std::array<int, page_tokens> tokens;
            bool operator==(const Prefix &) const = default;
        };
        struct PrefixHash {
            size_t operator()(const Prefix &prefix) const {
                uint64_t hash = prefix.parent;
                for (int token : prefix.tokens)
                    hash ^= static_cast<uint32_t>(token) + 0x9e3779b97f4a7c15ull +
                            (hash << 6) + (hash >> 2);
                return static_cast<size_t>(hash);
            }
        };
        struct Page {
            Floats data;
            uint64_t identity = 0;
            uint64_t idle_since = 0;
            size_t references = 0;
            std::optional<Prefix> prefix;
        };
        size_t width_, plane_, values_per_page_;
        std::vector<Page> pages_;
        std::unordered_map<Prefix, size_t, PrefixHash> prefixes_;
        uint64_t clock_ = 0;
        bool prefix_cache_;
        Prefix key(size_t parent, std::span<const int, page_tokens> tokens) const {
            Prefix prefix{parent == missing ? 0 : pages_[parent].identity, {}};
            std::copy(tokens.begin(), tokens.end(), prefix.tokens.begin());
            return prefix;
        }

    public:
        static size_t page_bytes(size_t layers, size_t width) {
            constexpr size_t limit = std::numeric_limits<size_t>::max();
            check(width <= limit / (page_tokens * 2 * sizeof(float)) / layers, "KV page is too large");
            return layers * width * page_tokens * 2 * sizeof(float);
        }
        BlockManager(size_t layers, size_t width, size_t pages, bool prefix_cache = true)
            : width_(width), plane_(page_tokens * width),
              values_per_page_(page_bytes(layers, width) / sizeof(float)), pages_(pages), prefix_cache_(prefix_cache) {}
        size_t capacity() const { return pages_.size(); }
        size_t find(size_t parent, std::span<const int, page_tokens> tokens) const {
            if (!prefix_cache_) return missing;
            auto found = prefixes_.find(key(parent, tokens));
            return found == prefixes_.end() ? missing : found->second;
        }
        size_t allocate() {
            size_t index = missing;
            for (size_t i = 0; i < pages_.size(); ++i) {
                const auto &page = pages_[i];
                if (page.references != 0) continue;
                if (index == missing || page.idle_since < pages_[index].idle_since) index = i;
                if (page.data.empty()) break;
            }
            if (index == missing) return missing;
            auto &page = pages_[index];
            if (page.data.empty()) page.data.resize(values_per_page_);
            if (page.prefix) {
                prefixes_.erase(*page.prefix);
                page.prefix.reset();
            }
            page.identity = ++clock_;
            return index;
        }
        void retain(size_t page) { ++pages_[page].references; }
        void release(size_t page) {
            if (--pages_[page].references == 0) pages_[page].idle_since = ++clock_;
        }
        size_t publish(size_t index, size_t parent, std::span<const int, page_tokens> tokens) {
            if (!prefix_cache_) return index;
            auto prefix = key(parent, tokens);
            auto [it, inserted] = prefixes_.emplace(prefix, index);
            if (inserted) pages_[index].prefix = prefix;
            return it->second;
        }
        float *row(size_t page, size_t layer, size_t slot, bool value) {
            return pages_[page].data.data() + (layer * 2 + value) * plane_ + slot * width_;
        }
    };

    struct ImageFeatures {
        size_t height, width;
        Floats embeddings;
    };

    struct EncodedImage {
        size_t rows = 0, columns = 0;
        std::vector<ImageFeatures> crops;
    };

    struct ImagePosition {
        size_t row, column, crop, patch;
        bool has_embedding() const { return crop != std::numeric_limits<size_t>::max(); }
    };

    struct ImageCanvas {
        size_t height, width;
        std::shared_ptr<const EncodedImage> image;
        std::vector<ImagePosition> positions;
    };

    class BlockTable {
        static constexpr size_t block = BlockManager::page_tokens;
        BlockManager &pool_;
        std::vector<size_t> pages_;
        std::vector<Floats> recurrent_;
        size_t position_ = 0;
        size_t parent() const { return pages_.empty() ? BlockManager::missing : pages_.back(); }
        void append_page(size_t index) {
            pages_.push_back(index);
            pool_.retain(index);
        }

    public:
        struct VisionInput {
            size_t marker;
            std::shared_ptr<const ImageCanvas> canvas;
        };
        std::optional<VisionInput> vision;
        explicit BlockTable(BlockManager &pool) : pool_(pool) {}
        BlockTable(const BlockTable &) = delete;
        BlockTable &operator=(const BlockTable &) = delete;
        ~BlockTable() { reset(); }
        size_t position() const { return position_; }
        Floats &recurrent_state(size_t layer, size_t count) {
            if (recurrent_.size() <= layer) recurrent_.resize(layer + 1);
            auto &state = recurrent_[layer];
            state.resize(count);
            return state;
        }
        size_t reuse_cached_blocks(std::span<const int> tokens) {
            size_t was = position_;
            while (reserved_tokens() == 0 && position_ % block == 0 && tokens.size() - position_ > block) {
                auto index = pool_.find(parent(), tokens.subspan(position_).first<block>());
                if (index == BlockManager::missing) break;
                append_page(index);
                position_ += block;
            }
            return position_ - was;
        }
        bool try_append_block() {
            if (position_ < pages_.size() * block) return true;
            auto index = pool_.allocate();
            if (index == BlockManager::missing) return false;
            append_page(index);
            return true;
        }
        size_t reserve_tokens(size_t requested) {
            while (pages_.size() * block - position_ < requested) {
                auto index = pool_.allocate();
                if (index == BlockManager::missing) break;
                append_page(index);
            }
            return std::min(requested, pages_.size() * block - position_);
        }
        size_t reserved_tokens() const { return pages_.size() * block - position_; }
        void commit_token(std::span<const int> tokens) {
            ++position_;
            if (position_ % block != 0) return;
            size_t slot = position_ / block - 1;
            size_t tail = pages_[slot];
            size_t previous = slot ? pages_[slot - 1] : BlockManager::missing;
            size_t canonical = pool_.publish(tail, previous, tokens.subspan(position_ - block).first<block>());
            if (canonical != tail) {
                pool_.retain(canonical);
                pages_[slot] = canonical;
                pool_.release(tail);
            }
        }
        float *row(size_t layer, size_t token, bool value) const {
            return pool_.row(pages_[token / block], layer, token % block, value);
        }
        using RecurrentState = std::vector<Floats>;
        const RecurrentState &recurrent() const { return recurrent_; }
        void keep_prefix(size_t length, RecurrentState state) {
            size_t pages = BlockManager::pages_for(length);
            while (pages_.size() > pages) {
                pool_.release(pages_.back());
                pages_.pop_back();
            }
            position_ = length;
            recurrent_ = std::move(state);
        }
        void swap_state(BlockTable &other) {
            pages_.swap(other.pages_);
            recurrent_.swap(other.recurrent_);
            std::swap(position_, other.position_);
        }
        void reset() {
            for (size_t page : pages_) pool_.release(page);
            pages_.clear();
            recurrent_.clear();
            position_ = 0;
        }
    };

    struct DenseMLP;
    struct MLPWorkspace;

    class Backend {
    public:
        using RangeWork = std::function<void(size_t, size_t)>;
        virtual ~Backend() = default;
        struct LinearSample {
            const float *input;
            float *output;
        };
        struct LinearGroup {
            const Weight *weight;
            std::vector<LinearSample> samples;
        };

        virtual void linear(const Weight &weight, std::span<const float> input, std::span<float> output) = 0;
        virtual void project_qkv(const Weight &q, const Weight &k, const Weight &v,
                         std::span<const float> input, Floats &queries, Floats &keys, Floats &values) = 0;
        virtual void linear_groups(std::span<const LinearGroup> groups, std::span<const size_t> active = {}) = 0;
        virtual void linear_batch(const Weight &weight, std::span<const float> input, std::span<float> output) = 0;
        virtual void embedding(const Weight &weight, int token, std::span<float> output) = 0;
        virtual void rms_forward(std::span<const float> input, const Weight &weight, float epsilon,
                                std::span<float> output) = 0;
        virtual void rms_forward_in_groups(std::span<float> values, const Weight &weight, float epsilon) = 0;
        virtual void apply_rotary_emb(std::span<float> projected, std::span<const float> sin,
                                     std::span<const float> cos) = 0;
        virtual void attention(const Config &config, const BlockTable &cache, size_t layer,
                              size_t position, std::span<const float> q, std::span<const float> k,
                              std::span<const float> v, std::span<float> output, Floats &scores) = 0;
        virtual void swiglu(std::span<float> gate, std::span<const float> up) = 0;
        virtual void add(Floats &destination, const Floats &residual) = 0;
        virtual void parallel_ranges(size_t count, const RangeWork &work) = 0;
        virtual void project_experts(std::span<const DenseMLP> experts, std::span<const size_t> chosen,
                                     const Floats &input, size_t hidden, MLPWorkspace &work) = 0;
    };

    class CPU final : public Backend {
        Workers workers_;
        template <class T>
        static float dot(const T *weights, const float *values, size_t count) {
            auto load = [](T value) {
                if constexpr (sizeof(T) == 2)
                    return bf16_float(value);
                else return value;
            };
            float a = 0, b = 0, c = 0, d = 0;
            size_t j = 0;
            for (; j + 3 < count; j += 4) {
                a += load(weights[j]) * values[j];
                b += load(weights[j + 1]) * values[j + 1];
                c += load(weights[j + 2]) * values[j + 2];
                d += load(weights[j + 3]) * values[j + 3];
            }
            for (; j < count; ++j) a += load(weights[j]) * values[j];
            return (a + b) + (c + d);
        }

    public:
        explicit CPU(size_t threads) : workers_(threads) {}
        static void linear_rows(const Weight &weight, std::span<const float> input,
                                size_t first, std::span<float> output) {
            if (!weight.int8.empty()) {
                for (size_t i = 0; i < output.size(); ++i) {
                    size_t row = first + i;
                    output[i] = dot(weight.int8.data() + row * weight.columns, input.data(), weight.columns) *
                                weight.scales[row];
                }
            } else if (weight.bf16.empty()) {
                for (size_t i = 0; i < output.size(); ++i)
                    output[i] = dot(weight.fp32.data() + (first + i) * weight.columns, input.data(), weight.columns);
            } else {
                for (size_t i = 0; i < output.size(); ++i)
                    output[i] = dot(weight.bf16.data() + (first + i) * weight.columns, input.data(), weight.columns);
            }
        }
        void parallel_ranges(size_t count, const RangeWork &work) override { workers_.rows(count, work); }
        void project_experts(std::span<const DenseMLP> experts, std::span<const size_t> chosen,
                             const Floats &input, size_t hidden, MLPWorkspace &work) override;
        void linear(const Weight &weight, std::span<const float> input, std::span<float> output) override {
            workers_.rows(weight.rows, [&](size_t first, size_t last)
                          { linear_rows(weight, input, first, output.subspan(first, last - first)); });
        }
        void project_qkv(const Weight &q, const Weight &k, const Weight &v,
                         std::span<const float> input, Floats &queries, Floats &keys, Floats &values) override {
            workers_.rows(q.rows + k.rows + v.rows, [&](size_t first, size_t last) {
            auto project = [&](const Weight& weight, size_t offset, Floats& output) {
                size_t begin = std::max(first, offset), end = std::min(last, offset + weight.rows);
                if (begin < end)
                    linear_rows(weight, input, begin - offset, std::span(output).subspan(begin - offset, end - begin));
            };
            project(q, 0, queries);
            project(k, q.rows, keys);
            project(v, q.rows + k.rows, values); });
        }
        template <class Work>
        void expert_rows(size_t experts, size_t width, Work work) {
            workers_.rows(experts * width, [&](size_t first, size_t last) {
            while (first < last) {
                size_t expert = first / width;
                size_t row = first % width;
                size_t count = std::min(last - first, width - row);
                work(expert, row, first, count);
                first += count;
            } });
        }
    private:
        static constexpr size_t token_tile = 4;
        template <size_t Count, class T>
        static void linear_tile(const T *weights, size_t columns, float scale, size_t row,
                                const LinearSample *samples) {
            std::array<std::array<float, 4>, Count> sums{};
            size_t col = 0;
            auto load = [](T value) {
                if constexpr (std::is_same_v<T, uint16_t>)
                    return bf16_float(value);
                else return static_cast<float>(value);
            };
            for (; col + 3 < columns; col += 4) {
                float a = load(weights[col]), b = load(weights[col + 1]);
                float c = load(weights[col + 2]), d = load(weights[col + 3]);
                for (size_t token = 0; token < Count; ++token) {
                    const float *x = samples[token].input + col;
                    sums[token][0] += a * x[0];
                    sums[token][1] += b * x[1];
                    sums[token][2] += c * x[2];
                    sums[token][3] += d * x[3];
                }
            }
            for (; col < columns; ++col) {
                float value = load(weights[col]);
                for (size_t token = 0; token < Count; ++token) sums[token][0] += value * samples[token].input[col];
            }
            for (size_t token = 0; token < Count; ++token) {
                const auto &sum = sums[token];
                samples[token].output[row] = ((sum[0] + sum[1]) + (sum[2] + sum[3])) * scale;
            }
        }
        template <class T>
        static void linear_batch_row(const T *weights, size_t columns, float scale, size_t row,
                                     std::span<const LinearSample> samples) {
            while (samples.size() >= token_tile) {
                linear_tile<token_tile>(weights, columns, scale, row, samples.data());
                samples = samples.subspan(token_tile);
            }
            switch (samples.size()) {
            case 3:
                linear_tile<3>(weights, columns, scale, row, samples.data());
                break;
            case 2:
                linear_tile<2>(weights, columns, scale, row, samples.data());
                break;
            case 1:
                linear_tile<1>(weights, columns, scale, row, samples.data());
                break;
            default:
                break;
            }
        }

    public:
        void linear_groups(std::span<const LinearGroup> groups, std::span<const size_t> active = {}) override {
            if (groups.empty()) return;
            size_t width = groups.front().weight->rows;
            expert_rows(active.empty() ? groups.size() : active.size(), width, [&](size_t group, size_t first, size_t, size_t count) {
            const auto& batch = groups[active.empty() ? group : active[group]];
            const auto& w = *batch.weight;
            for (size_t row = first; row < first + count; ++row) {
                size_t offset = row * w.columns;
                if (!w.int8.empty())
                    linear_batch_row(w.int8.data() + offset, w.columns, w.scales[row], row, batch.samples);
                else if (!w.bf16.empty()) linear_batch_row(w.bf16.data() + offset, w.columns, 1.0f, row, batch.samples);
                else linear_batch_row(w.fp32.data() + offset, w.columns, 1.0f, row, batch.samples);
            } });
        }
        void linear_batch(const Weight &weight, std::span<const float> input, std::span<float> output) override {
            LinearGroup group{&weight, {}};
            size_t count = input.size() / weight.columns;
            group.samples.reserve(count);
            for (size_t token = 0; token < count; ++token)
                group.samples.push_back({input.data() + token * weight.columns, output.data() + token * weight.rows});
            linear_groups(std::span(&group, 1));
        }
        void embedding(const Weight &weight, int token, std::span<float> output) override {
            size_t first = static_cast<size_t>(token) * weight.columns;
            for (size_t i = 0; i < output.size(); ++i) output[i] = weight.at(first + i);
        }
        void rms_forward(std::span<const float> input, const Weight &weight, float epsilon,
                                std::span<float> output) override {
            float squares = dot(input.data(), input.data(), input.size());
            float scale = 1.0f / std::sqrt(squares / static_cast<float>(input.size()) + epsilon);
            for (size_t i = 0; i < input.size(); ++i) output[i] = input[i] * scale * weight.at(i);
        }
        void rms_forward_in_groups(std::span<float> values, const Weight &weight, float epsilon) override {
            if (weight.rows == 0 || values.size() % weight.rows != 0) fail("Invalid grouped RMSNorm dimensions");
            for (size_t offset = 0; offset < values.size(); offset += weight.rows) {
                auto group = values.subspan(offset, weight.rows);
                rms_forward(group, weight, epsilon, group);
            }
        }
        void apply_rotary_emb(std::span<float> projected, std::span<const float> sin,
                                     std::span<const float> cos) override {
            size_t half = sin.size();
            size_t dim = 2 * half;
            if (half == 0 || cos.size() != half || projected.size() % dim != 0)
                fail("Invalid rotary embedding dimensions");
            for (size_t head = 0; head < projected.size(); head += dim) {
                auto row = projected.subspan(head, dim);
                for (size_t i = 0; i < half; ++i) {
                    float a = row[i], b = row[i + half];
                    row[i] = a * cos[i] - b * sin[i];
                    row[i + half] = b * cos[i] + a * sin[i];
                }
            }
        }
        void attention(const Config &config, const BlockTable &cache, size_t layer,
                              size_t position, std::span<const float> q, std::span<const float> k,
                              std::span<const float> v, std::span<float> output, Floats &scores) override {
            size_t dim = config.head_dim;
            std::copy(k.begin(), k.end(), cache.row(layer, position, false));
            std::copy(v.begin(), v.end(), cache.row(layer, position, true));
            float scale = 1 / std::sqrt(static_cast<float>(dim));
            size_t heads_per_kv = config.heads / config.kv_heads;
            size_t length = position + 1;
            size_t width = config.kv_heads * dim;
            for (size_t first = 0; first < config.heads;) {
                // Pair queries sharing a KV head so each page is visited once per pair.
                size_t heads = std::min(size_t{2}, heads_per_kv - first % heads_per_kv);
                size_t kv = first / heads_per_kv * dim;
                std::array<float, 2> maxima, sums{};
                maxima.fill(-std::numeric_limits<float>::infinity());
                for (size_t page = 0; page < length; page += BlockManager::page_tokens) {
                    const float *keys = cache.row(layer, page, false) + kv;
                    size_t slots = std::min(BlockManager::page_tokens, length - page);
                    for (size_t h = 0; h < heads; ++h) {
                        const float *query = q.data() + (first + h) * dim;
                        for (size_t t = 0; t < slots; ++t) {
                            float score = dot(query, keys + t * width, dim) * scale;
                            scores[h * length + page + t] = score;
                            maxima[h] = std::max(maxima[h], score);
                        }
                    }
                }
                for (size_t h = 0; h < heads; ++h) {
                    for (float &score : std::span(scores).subspan(h * length, length)) {
                        score = std::exp(score - maxima[h]);
                        sums[h] += score;
                    }
                }
                std::fill_n(output.data() + first * dim, heads * dim, 0.0f);
                for (size_t page = 0; page < length; page += BlockManager::page_tokens) {
                    const float *values = cache.row(layer, page, true) + kv;
                    size_t slots = std::min(BlockManager::page_tokens, length - page);
                    for (size_t h = 0; h < heads; ++h) {
                        float *row = output.data() + (first + h) * dim;
                        for (size_t t = 0; t < slots; ++t) {
                            float probability = scores[h * length + page + t] / sums[h];
                            for (size_t j = 0; j < dim; ++j) row[j] += probability * values[t * width + j];
                        }
                    }
                }
                first += heads;
            }
        }
        void swiglu(std::span<float> gate, std::span<const float> up) override {
            for (size_t i = 0; i < gate.size(); ++i) gate[i] = gate[i] / (1 + std::exp(-gate[i])) * up[i];
        }
        void add(Floats &destination, const Floats &residual) override {
            for (size_t i = 0; i < destination.size(); ++i) destination[i] += residual[i];
        }
    };

    std::shared_ptr<Backend> make_backend(size_t threads) {
        return std::make_shared<CPU>(threads);
    }

    struct DenseMLP {
        Weight gate, up, down;
        DenseMLP(ModelWeights &file, const std::string &prefix, const Config &config)
            : gate(file.load_weight(prefix + "gate_proj.weight", config.intermediate, config.hidden)),
              up(file.load_weight(prefix + "up_proj.weight", config.intermediate, config.hidden)),
              down(file.load_weight(prefix + "down_proj.weight", config.hidden, config.intermediate)) {}
        void forward(Backend &backend, const Floats &input, Floats &output, Floats &g, Floats &u) const {
            backend.linear(gate, input, g);
            backend.linear(up, input, u);
            backend.swiglu(g, u);
            backend.linear(down, g, output);
        }
    };

    struct BatchWorkspace {
        Floats x, normalized, projected, q, k, v, attended, sin, cos, logits;
        Floats routing, probabilities, gate, up, down;
        std::vector<size_t> ids, active_experts;
        std::vector<Backend::LinearGroup> gate_groups, up_groups, down_groups;
    };

    struct MLPWorkspace {
        Floats gate, up, expert_output, routing;
        std::vector<size_t> expert_ids;
        explicit MLPWorkspace(const Config &config)
            : gate(config.intermediate * std::max(size_t{1}, config.experts_per_token)), up(gate.size()),
              expert_output(config.hidden * config.experts_per_token), routing(config.experts),
              expert_ids(config.experts) {}
    };

    void CPU::project_experts(std::span<const DenseMLP> experts, std::span<const size_t> chosen,
                              const Floats &input, size_t hidden, MLPWorkspace &work) {
        size_t intermediate = experts.front().gate.rows;
        auto gates = std::span(work.gate);
        auto ups = std::span(work.up);
        auto expert_outputs = std::span(work.expert_output);
        expert_rows(chosen.size(), intermediate,
                            [&](size_t slot, size_t row, size_t offset, size_t count) {
                                const auto &expert = experts[chosen[slot]];
                                auto gate = gates.subspan(offset, count);
                                auto up = ups.subspan(offset, count);
                                linear_rows(expert.gate, input, row, gate);
                                linear_rows(expert.up, input, row, up);
                                swiglu(gate, up);
                            });
        expert_rows(chosen.size(), hidden,
                            [&](size_t slot, size_t row, size_t offset, size_t count) {
                                linear_rows(experts[chosen[slot]].down, gates.subspan(slot * intermediate, intermediate),
                                                    row, expert_outputs.subspan(offset, count));
                            });
    }

    class SparseMLP {
        Weight router_;
        std::vector<DenseMLP> experts_;
        size_t top_k_;
        bool normalize_weights_;
        float route(std::span<float> routing, std::span<size_t> ids) const {
            float maximum = *std::max_element(routing.begin(), routing.end());
            check(std::isfinite(maximum), "MoE router produced non-finite logits");
            float total = 0;
            for (size_t i = 0; i < routing.size(); ++i) {
                ids[i] = i;
                routing[i] = std::exp(routing[i] - maximum);
                total += routing[i];
            }
            auto chosen = ids.first(top_k_);
            std::partial_sort(ids.begin(), ids.begin() + top_k_, ids.end(), [&](size_t a, size_t b) { return routing[a] == routing[b] ? a < b : routing[a] > routing[b]; });
            std::sort(chosen.begin(), chosen.end());
            if (normalize_weights_) {
                total = 0;
                for (size_t id : chosen) total += routing[id];
            }
            return total;
        }

    public:
        SparseMLP(ModelWeights &file, const std::string &prefix, const Config &config)
            : router_(file.load_weight(prefix + "gate.weight", config.experts, config.hidden)),
              top_k_(config.experts_per_token), normalize_weights_(config.normalize_router_weights) {
            experts_.reserve(config.experts);
            for (size_t i = 0; i < config.experts; ++i)
                experts_.emplace_back(file, prefix + "experts." + std::to_string(i) + ".", config);
        }
        void forward(Backend &backend, const Floats &input, Floats &output, MLPWorkspace &work) const {
            backend.linear(router_, input, work.routing);
            float total = route(work.routing, work.expert_ids);
            auto chosen = std::span(work.expert_ids).first(top_k_);
            size_t hidden = output.size();
            backend.project_experts(experts_, chosen, input, hidden, work);
            auto expert_outputs = std::span(work.expert_output);
            std::fill(output.begin(), output.end(), 0.0f);
            for (size_t slot = 0; slot < chosen.size(); ++slot) {
                float weight = work.routing[chosen[slot]] / total;
                auto expert_output = expert_outputs.subspan(slot * hidden, hidden);
                for (size_t i = 0; i < hidden; ++i) output[i] += weight * expert_output[i];
            }
        }
        void forward_batch(Backend &backend, std::span<const float> input,
                           std::span<float> output, size_t count, BatchWorkspace &work) const {
            size_t hidden = router_.columns;
            size_t intermediate = experts_.front().gate.rows;
            size_t expert_count = experts_.size();
            auto [routing, probabilities, ids] = std::tie(work.routing, work.probabilities, work.ids);
            auto [gate, up, down] = std::tie(work.gate, work.up, work.down);
            routing.resize(count * expert_count);
            probabilities.resize(count * top_k_);
            ids.resize(expert_count);
            gate.resize(count * top_k_ * intermediate);
            up.resize(gate.size());
            down.resize(count * top_k_ * hidden);
            auto prepare = [&](auto &groups, auto member) {
                groups.resize(expert_count);
                for (size_t i = 0; i < expert_count; ++i) {
                    groups[i].weight = &(experts_[i].*member);
                    groups[i].samples.clear();
                }
            };
            auto [gate_groups, up_groups, down_groups] =
                std::tie(work.gate_groups, work.up_groups, work.down_groups);
            prepare(gate_groups, &DenseMLP::gate);
            prepare(up_groups, &DenseMLP::up);
            prepare(down_groups, &DenseMLP::down);
            backend.linear_batch(router_, input, routing);
            for (size_t token = 0; token < count; ++token) {
                auto weights = std::span(routing).subspan(token * expert_count, expert_count);
                float total = route(weights, ids);
                for (size_t i = 0; i < top_k_; ++i) {
                    size_t expert = ids[i];
                    size_t slot = token * top_k_ + i;
                    probabilities[slot] = weights[expert] / total;
                    const float *x = input.data() + token * hidden;
                    float *g = gate.data() + slot * intermediate;
                    gate_groups[expert].samples.push_back({x, g});
                    up_groups[expert].samples.push_back({x, up.data() + slot * intermediate});
                    down_groups[expert].samples.push_back({g, down.data() + slot * hidden});
                }
            }
            auto &active = work.active_experts;
            active.clear();
            for (size_t i = 0; i < expert_count; ++i)
                if (!gate_groups[i].samples.empty()) active.push_back(i);
            backend.linear_groups(gate_groups, active);
            backend.linear_groups(up_groups, active);
            backend.swiglu(gate, up);
            backend.linear_groups(down_groups, active);
            std::fill(output.begin(), output.end(), 0.0f);
            for (size_t token = 0; token < count; ++token) {
                auto result = output.subspan(token * hidden, hidden);
                for (size_t i = 0; i < top_k_; ++i) {
                    size_t slot = token * top_k_ + i;
                    for (size_t col = 0; col < hidden; ++col)
                        result[col] += probabilities[slot] * down[slot * hidden + col];
                }
            }
        }
    };

    struct AttentionWeights {
        Weight q, k, v, o, q_norm, k_norm;
        AttentionWeights(ModelWeights &file, const std::string &prefix, const Config &config)
            : q(file.load_weight(prefix + "q_proj.weight", config.heads * config.head_dim, config.hidden)),
              k(file.load_weight(prefix + "k_proj.weight", config.kv_heads * config.head_dim, config.hidden)),
              v(file.load_weight(prefix + "v_proj.weight", config.kv_heads * config.head_dim, config.hidden)),
              o(file.load_weight(prefix + "o_proj.weight", config.hidden, config.heads * config.head_dim)) {
            if (config.architecture != Architecture::minicpm5) {
                bool olmoe = config.architecture == Architecture::olmoe;
                q_norm = file.load_weight(prefix + "q_norm.weight", config.head_dim * (olmoe ? config.heads : 1));
                k_norm = file.load_weight(prefix + "k_norm.weight", config.head_dim * (olmoe ? config.kv_heads : 1));
            }
        }
        void normalize_qk(Backend &backend, std::span<float> queries, std::span<float> keys, float epsilon) const {
            if (q_norm.rows == 0) return;
            backend.rms_forward_in_groups(queries, q_norm, epsilon);
            backend.rms_forward_in_groups(keys, k_norm, epsilon);
        }
    };

    struct Layer {
        using MLP = std::variant<DenseMLP, SparseMLP>;
        Weight input_norm, post_norm;
        AttentionWeights attention;
        MLP mlp;
        Layer(ModelWeights &file, const std::string &prefix, const Config &config)
            : input_norm(file.load_weight(prefix + "input_layernorm.weight", config.hidden)),
              post_norm(file.load_weight(prefix + "post_attention_layernorm.weight", config.hidden)),
              attention(file, prefix + "self_attn.", config),
              mlp(config.experts ? MLP(std::in_place_type<SparseMLP>, file, prefix + "mlp.", config)
                                 : MLP(std::in_place_type<DenseMLP>, file, prefix + "mlp.", config)) {}
        void feed_forward(Backend &backend, const Floats &input, Floats &output, MLPWorkspace &work) const {
            if (const auto *dense = std::get_if<DenseMLP>(&mlp))
                dense->forward(backend, input, output, work.gate, work.up);
            else std::get<SparseMLP>(mlp).forward(backend, input, output, work);
        }
        void feed_forward_batch(Backend &backend, std::span<const float> input,
                                std::span<float> output, size_t count, BatchWorkspace &work) const {
            if (const auto *dense = std::get_if<DenseMLP>(&mlp)) {
                auto &gate = work.gate;
                auto &up = work.up;
                gate.resize(count * dense->gate.rows);
                up.resize(gate.size());
                backend.linear_batch(dense->gate, input, gate);
                backend.linear_batch(dense->up, input, up);
                backend.swiglu(gate, up);
                backend.linear_batch(dense->down, gate, output);
            } else {
                std::get<SparseMLP>(mlp).forward_batch(backend, input, output, count, work);
            }
        }
    };

    class Decoder {
    public:
        virtual ~Decoder() = default;
        virtual std::span<const float> forward_prefill(BlockTable &state,
                                                       std::span<const int> tokens, bool need_logits) = 0;
        virtual std::span<const float> forward_decode(std::span<BlockTable *const> states,
                                                      std::span<const int> tokens) = 0;
    };

    class Transformer final : public Decoder {
        Config config_;
        size_t context_;
        Weight embeddings_, final_norm_, head_;
        std::vector<Layer> layers_;
        std::shared_ptr<Backend> backend_;
        Floats x_, normalized_, q_, k_, v_, attention_, projected_, logits_;
        Floats frequencies_, sin_, cos_, scores_;
        MLPWorkspace mlp_work_;
        BatchWorkspace batch_;
        void prepare_rotary(size_t position, std::span<float> sin, std::span<float> cos) const {
            for (size_t i = 0; i < frequencies_.size(); ++i) {
                float angle = frequencies_[i] * static_cast<float>(position);
                sin[i] = std::sin(angle);
                cos[i] = std::cos(angle);
            }
        }

    public:
        Transformer(const Config &config, const fs::path &directory, size_t threads, size_t context)
            : Transformer(config, directory, make_backend(threads), context) {}
        Transformer(const Config &config, const fs::path &directory, std::shared_ptr<Backend> backend, size_t context)
            : config_(config), context_(context), backend_(std::move(backend)),
              x_(config.hidden), normalized_(config.hidden), q_(config.heads * config.head_dim),
              k_(config.kv_heads * config.head_dim), v_(k_.size()), attention_(q_.size()),
              projected_(config.hidden),
              logits_(config.vocab), frequencies_(config.head_dim / 2),
              sin_(frequencies_.size()), cos_(frequencies_.size()), scores_(context * std::min(size_t{2}, config.heads / config.kv_heads)), mlp_work_(config) {
            ModelWeights file(directory);
            embeddings_ = file.load_weight("model.embed_tokens.weight", config.vocab, config.hidden);
            final_norm_ = file.load_weight("model.norm.weight", config.hidden);
            if (!config.tied) head_ = file.load_weight("lm_head.weight", config.vocab, config.hidden);
            layers_.reserve(config.layers);
            for (size_t i = 0; i < config.layers; ++i)
                layers_.emplace_back(file, "model.layers." + std::to_string(i) + ".", config);
            for (size_t i = 0; i < frequencies_.size(); ++i)
                frequencies_[i] = std::pow(config.theta, -static_cast<float>(i) / frequencies_.size());
        }
        std::span<const float> forward(const BlockTable &sequence, int token, bool need_logits) {
            check(token >= 0 && static_cast<size_t>(token) < config_.vocab, "Token ID out of range");
            backend_->embedding(embeddings_, token, x_);
            const auto &c = config_;
            prepare_rotary(sequence.position(), sin_, cos_);
            for (size_t i = 0; i < layers_.size(); ++i) {
                const auto &layer = layers_[i];
                const auto &attention = layer.attention;
                backend_->rms_forward(x_, layer.input_norm, c.epsilon, normalized_);
                backend_->project_qkv(attention.q, attention.k, attention.v, normalized_, q_, k_, v_);
                attention.normalize_qk(*backend_, q_, k_, c.epsilon);
                backend_->apply_rotary_emb(q_, sin_, cos_);
                backend_->apply_rotary_emb(k_, sin_, cos_);
                backend_->attention(c, sequence, i, sequence.position(), q_, k_, v_, attention_, scores_);
                backend_->linear(attention.o, attention_, projected_);
                backend_->add(x_, projected_);
                backend_->rms_forward(x_, layer.post_norm, c.epsilon, normalized_);
                layer.feed_forward(*backend_, normalized_, projected_, mlp_work_);
                backend_->add(x_, projected_);
            }
            if (!need_logits) return {};
            backend_->rms_forward(x_, final_norm_, c.epsilon, normalized_);
            backend_->linear(config_.tied ? embeddings_ : head_, normalized_, logits_);
            return logits_;
        }
        std::span<const float> forward_prefill(BlockTable &sequence, std::span<const int> tokens,
                                               bool need_logits) override {
            if (tokens.size() == 1) {
                check(sequence.reserved_tokens() && sequence.position() < context_, "Invalid prefill position");
                return forward(sequence, tokens.front(), need_logits);
            }
            return forward_batch(sequence, tokens, {}, need_logits);
        }
        std::span<const float> forward_decode(std::span<BlockTable *const> lanes,
                                              std::span<const int> tokens) override {
            check(!lanes.empty() && lanes.size() == tokens.size(), "Invalid decode batch");
            return forward_batch(*lanes.front(), tokens, lanes, true);
        }

    private:
        // Empty lanes indicate consecutive tokens in one prompt. Decode has one sequence per token.
        std::span<const float> forward_batch(const BlockTable &sequence, std::span<const int> tokens,
                                             std::span<BlockTable *const> lanes, bool need_logits) {
            size_t start = sequence.position();
            size_t count = tokens.size();
            check(count > 0, "Empty model batch");
            if (lanes.empty())
                check(count <= sequence.reserved_tokens() && start + count <= context_, "Invalid prefill chunk");
            else {
                check(lanes.size() == count, "Invalid decode batch");
                for (const auto *lane : lanes)
                    check(lane && lane->reserved_tokens() && lane->position() < context_, "Invalid decode lane");
            }
            auto position = [&](size_t i) { return lanes.empty() ? start + i : lanes[i]->position(); };
            const auto &c = config_;
            size_t q_width = q_.size(), kv_width = k_.size(), rotary_width = frequencies_.size();
            auto [x, normalized, projected] = std::tie(batch_.x, batch_.normalized, batch_.projected);
            auto [q, k, v, attended] = std::tie(batch_.q, batch_.k, batch_.v, batch_.attended);
            auto [sin, cos] = std::tie(batch_.sin, batch_.cos);
            x.resize(count * c.hidden);
            normalized.resize(x.size());
            projected.resize(x.size());
            q.resize(count * q_width);
            attended.resize(q.size());
            k.resize(count * kv_width);
            v.resize(k.size());
            sin.resize(count * rotary_width);
            cos.resize(sin.size());
            auto row = [](Floats &data, size_t token, size_t width) {
                return std::span(data).subspan(token * width, width);
            };
            for (size_t token = 0; token < count; ++token) {
                int id = tokens[token];
                check(id >= 0 && static_cast<size_t>(id) < c.vocab, "Token ID out of range");
                backend_->embedding(embeddings_, id, row(x, token, c.hidden));
                prepare_rotary(position(token), row(sin, token, rotary_width), row(cos, token, rotary_width));
            }
            auto normalize = [&](const Weight &weight) {
                for (size_t token = 0; token < count; ++token)
                    backend_->rms_forward(row(batch_.x, token, c.hidden), weight, c.epsilon,
                                         row(batch_.normalized, token, c.hidden));
            };
            for (size_t i = 0; i < layers_.size(); ++i) {
                const auto &layer = layers_[i];
                const auto &attention = layer.attention;
                normalize(layer.input_norm);
                backend_->linear_batch(attention.q, normalized, q);
                backend_->linear_batch(attention.k, normalized, k);
                backend_->linear_batch(attention.v, normalized, v);
                for (size_t token = 0; token < count; ++token) {
                    auto q_row = row(q, token, q_width);
                    auto k_row = row(k, token, kv_width);
                    auto s = row(sin, token, rotary_width);
                    auto co = row(cos, token, rotary_width);
                    attention.normalize_qk(*backend_, q_row, k_row, c.epsilon);
                    backend_->apply_rotary_emb(q_row, s, co);
                    backend_->apply_rotary_emb(k_row, s, co);
                    backend_->attention(c, lanes.empty() ? sequence : *lanes[token], i, position(token), q_row, k_row,
                                       row(v, token, kv_width), row(attended, token, q_width), scores_);
                }
                backend_->linear_batch(attention.o, attended, projected);
                backend_->add(x, projected);
                normalize(layer.post_norm);
                layer.feed_forward_batch(*backend_, normalized, projected, count, batch_);
                backend_->add(x, projected);
            }
            if (!need_logits) return {};
            if (!lanes.empty()) {
                normalize(final_norm_);
                batch_.logits.resize(count * c.vocab);
                backend_->linear_batch(c.tied ? embeddings_ : head_, normalized, batch_.logits);
                return batch_.logits;
            }
            backend_->rms_forward(row(x, count - 1, c.hidden), final_norm_, c.epsilon, normalized_);
            backend_->linear(c.tied ? embeddings_ : head_, normalized_, logits_);
            return logits_;
        }
    };

    Weight load_offset_norm(ModelWeights &file, const std::string &name, size_t width) {
        auto stored = file.load_weight(name, width);
        Weight result;
        result.rows = width;
        result.fp32.resize(width);
        for (size_t i = 0; i < width; ++i) result.fp32[i] = 1.0f + stored.at(i);
        return result;
    }

    float sigmoid(float value) { return 1.0f / (1.0f + std::exp(-value)); }

    struct DeltaAttention {
        Weight qkv, z, beta, decay, conv, decay_log, dt_bias, norm, out;

        DeltaAttention(ModelWeights &file, const std::string &p, const Config &c)
            : qkv(file.load_weight(p + "in_proj_qkv.weight",
                                  2 * c.linear_k_heads * c.linear_k_dim + c.linear_v_heads * c.linear_v_dim, c.hidden)),
              z(file.load_weight(p + "in_proj_z.weight", c.linear_v_heads * c.linear_v_dim, c.hidden)),
              beta(file.load_weight(p + "in_proj_b.weight", c.linear_v_heads, c.hidden)),
              decay(file.load_weight(p + "in_proj_a.weight", c.linear_v_heads, c.hidden)),
              conv(file.load_weight(p + "conv1d.weight", qkv.rows, c.conv_width, true)),
              decay_log(file.load_weight(p + "A_log", c.linear_v_heads)),
              dt_bias(file.load_weight(p + "dt_bias", c.linear_v_heads)),
              norm(file.load_weight(p + "norm.weight", c.linear_v_dim)),
              out(file.load_weight(p + "out_proj.weight", c.hidden, z.rows)) {}

        void forward(Backend &backend, const Config &c, BlockTable &state, size_t layer,
                     const Floats &input, Floats &output) const {
            size_t kdim = c.linear_k_dim, vdim = c.linear_v_dim, kernel = c.conv_width;
            size_t key_width = c.linear_k_heads * kdim;
            size_t conv_size = qkv.rows * kernel;
            auto &memory = state.recurrent_state(layer, conv_size + c.linear_v_heads * kdim * vdim);
            Floats projected(qkv.rows), gate(z.rows), b(beta.rows), a(decay.rows), mixed(z.rows), delta(vdim);
            backend.linear(qkv, input, projected);
            backend.linear(z, input, gate);
            backend.linear(beta, input, b);
            backend.linear(decay, input, a);
            for (size_t channel = 0; channel < qkv.rows; ++channel) {
                size_t base = channel * kernel;
                auto *window = memory.data() + base;
                std::move(window + 1, window + kernel, window);
                window[kernel - 1] = projected[channel];
                float sum = 0;
                for (size_t tap = 0; tap < kernel; ++tap) sum += window[tap] * conv.at(base + tap);
                projected[channel] = sum * sigmoid(sum);
            }
            for (size_t head = 0; head < c.linear_k_heads; ++head) {
                auto q = std::span(projected).subspan(head * kdim, kdim);
                auto k = std::span(projected).subspan(key_width + head * kdim, kdim);
                float q2 = 0, k2 = 0;
                for (size_t i = 0; i < kdim; ++i) {
                    q2 += q[i] * q[i];
                    k2 += k[i] * k[i];
                }
                float qscale = 1.0f / (std::sqrt(q2 + 1e-6f) * std::sqrt(static_cast<float>(kdim)));
                float kscale = 1.0f / std::sqrt(k2 + 1e-6f);
                for (size_t i = 0; i < kdim; ++i) {
                    q[i] *= qscale;
                    k[i] *= kscale;
                }
            }
            for (size_t head = 0; head < c.linear_v_heads; ++head) {
                size_t kh = head / (c.linear_v_heads / c.linear_k_heads);
                const float *q = projected.data() + kh * kdim;
                const float *k = projected.data() + key_width + kh * kdim;
                const float *v = projected.data() + 2 * key_width + head * vdim;
                auto result = std::span(mixed).subspan(head * vdim, vdim);
                float rate = a[head] + dt_bias.at(head);
                float softplus = std::max(rate, 0.0f) + std::log1p(std::exp(-std::abs(rate)));
                float retain = std::exp(-std::exp(decay_log.at(head)) * softplus);
                float update = sigmoid(b[head]);
                float *matrix = memory.data() + conv_size + head * kdim * vdim;
                std::fill(delta.begin(), delta.end(), 0.0f);
                for (size_t i = 0; i < kdim; ++i)
                    for (size_t j = 0; j < vdim; ++j) {
                        auto &cell = matrix[i * vdim + j];
                        cell *= retain;
                        delta[j] += cell * k[i];
                    }
                for (size_t j = 0; j < vdim; ++j) delta[j] = (v[j] - delta[j]) * update;
                for (size_t i = 0; i < kdim; ++i)
                    for (size_t j = 0; j < vdim; ++j) {
                        auto &cell = matrix[i * vdim + j];
                        cell += k[i] * delta[j];
                        result[j] += q[i] * cell;
                    }
                backend.rms_forward(result, norm, c.epsilon, result);
                for (size_t j = 0; j < vdim; ++j) {
                    float g = gate[head * vdim + j];
                    result[j] *= g * sigmoid(g);
                }
            }
            backend.linear(out, mixed, output);
        }
    };

    struct GatedAttention {
        Weight q, k, v, o, q_norm, k_norm;

        GatedAttention(ModelWeights &file, const std::string &p, const Config &c)
            : q(file.load_weight(p + "q_proj.weight", 2 * c.heads * c.head_dim, c.hidden)),
              k(file.load_weight(p + "k_proj.weight", c.kv_heads * c.head_dim, c.hidden)),
              v(file.load_weight(p + "v_proj.weight", c.kv_heads * c.head_dim, c.hidden)),
              o(file.load_weight(p + "o_proj.weight", c.hidden, c.heads * c.head_dim)),
              q_norm(load_offset_norm(file, p + "q_norm.weight", c.head_dim)),
              k_norm(load_offset_norm(file, p + "k_norm.weight", c.head_dim)) {}

        void forward(Backend &backend, const Config &c, const BlockTable &state, size_t layer,
                     size_t position, const Floats &input, Floats &output,
                     const Floats &sin, const Floats &cos, Floats &scores) const {
            Floats qg(q.rows), query(q.rows / 2), keys(k.rows), values(v.rows), attention(query.size());
            backend.linear(q, input, qg);
            backend.linear(k, input, keys);
            backend.linear(v, input, values);
            for (size_t h = 0; h < c.heads; ++h)
                std::copy_n(qg.data() + 2 * h * c.head_dim, c.head_dim, query.data() + h * c.head_dim);
            auto rotate = [&](Floats &projected, const Weight &weight) {
                backend.rms_forward_in_groups(projected, weight, c.epsilon);
                for (size_t offset = 0; offset < projected.size(); offset += c.head_dim)
                    backend.apply_rotary_emb(std::span(projected).subspan(offset, c.rotary_dim), sin, cos);
            };
            rotate(query, q_norm);
            rotate(keys, k_norm);
            backend.attention(c, state, layer, position, query, keys, values, attention, scores);
            for (size_t h = 0; h < c.heads; ++h)
                for (size_t d = 0; d < c.head_dim; ++d)
                    attention[h * c.head_dim + d] *= sigmoid(qg[(2 * h + 1) * c.head_dim + d]);
            backend.linear(o, attention, output);
        }
    };

    struct RgbImage {
        size_t width, height;
        std::vector<uint8_t> pixels;

        static RgbImage load(const fs::path &path) {
            auto file = open_file(path);
            auto field = [&]() {
                while (file >> std::ws && file.peek() == '#')
                    file.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
                std::string value;
                check(static_cast<bool>(file >> value), "Incomplete PPM header");
                return value;
            };
            check(field() == "P6", "Expected a binary RGB PPM (P6)");
            auto dimension = [&]() {
                auto value = field();
                size_t number = 0;
                auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
                check(error == std::errc{} && end == value.data() + value.size() &&
                          number > 0 && number <= 8192, "Invalid PPM dimension");
                return number;
            };
            size_t width = dimension(), height = dimension();
            check(field() == "255", "Expected 8-bit RGB samples in PPM");
            auto delimiter = file.get();
            check(delimiter != std::char_traits<char>::eof() && std::isspace(static_cast<unsigned char>(delimiter)), "Invalid PPM header");
            if (delimiter == '\r' && file.peek() == '\n') file.get();
            RgbImage result{width, height, std::vector<uint8_t>(width * height * 3)};
            check(static_cast<bool>(file.read(reinterpret_cast<char *>(result.pixels.data()),
                                              static_cast<std::streamsize>(result.pixels.size()))),
                  "Incomplete PPM raster");
            return result;
        }
    };

    RgbImage resize_bicubic(RgbImage image, size_t width, size_t height) {
        constexpr int precision = 22;
        auto resize_axis = [](const RgbImage &source, size_t length, bool vertical) {
            size_t old_length = vertical ? source.height : source.width;
            double scale = static_cast<double>(old_length) / length;
            double stretch = std::max(scale, 1.0);
            RgbImage result{vertical ? source.width : length, vertical ? length : source.height, {}};
            result.pixels.resize(result.width * result.height * 3);
            size_t lines = vertical ? source.width : source.height;
            for (size_t target = 0; target < length; ++target) {
                double center = (target + 0.5) * scale;
                auto first = static_cast<size_t>(std::max(0.0, std::floor(center - 2 * stretch + 0.5)));
                auto last = static_cast<size_t>(std::min(double(old_length), std::floor(center + 2 * stretch + 0.5)));
                std::vector<double> weights(last - first);
                for (size_t sample = first; sample < last; ++sample) {
                    double x = std::abs((sample + 0.5 - center) / stretch);
                    weights[sample - first] = x < 1 ? ((1.5 * x - 2.5) * x) * x + 1 :
                                              x < 2 ? ((-0.5 * x + 2.5) * x - 4) * x + 2 : 0;
                }
                double total = std::accumulate(weights.begin(), weights.end(), 0.0);
                std::vector<int> taps;
                taps.reserve(weights.size());
                for (double weight : weights)
                    taps.push_back(static_cast<int>(std::lround(weight / total * (1 << precision))));
                for (size_t line = 0; line < lines; ++line) {
                    auto output = (vertical ? target * result.width + line : line * result.width + target) * 3;
                    for (size_t c = 0; c < 3; ++c) {
                        int sum = 1 << (precision - 1);
                        for (size_t sample = first; sample < last; ++sample) {
                            auto input = (vertical ? sample * source.width + line : line * source.width + sample) * 3;
                            sum += taps[sample - first] * source.pixels[input + c];
                        }
                        result.pixels[output + c] = static_cast<uint8_t>(std::clamp(sum >> precision, 0, 255));
                    }
                }
            }
            return result;
        };
        auto width_reduction = static_cast<int64_t>(image.width) - static_cast<int64_t>(width);
        auto height_reduction = static_cast<int64_t>(image.height) - static_cast<int64_t>(height);
        bool vertical_first = height_reduction > 0 && height_reduction > 2 * width_reduction;
        if (vertical_first) image = resize_axis(image, height, true);
        if (image.width != width) image = resize_axis(image, width, false);
        if (image.height != height) image = resize_axis(image, height, true);
        return image;
    }

    size_t round_ratio(size_t numerator, size_t denominator) {
        size_t n = numerator / denominator, remainder = numerator % denominator;
        return n + (2 * remainder > denominator || (2 * remainder == denominator && n % 2));
    }

    struct VisionLinear {
        Weight weight, bias;
        VisionLinear(ModelWeights &file, const std::string &p, size_t in, size_t out, size_t patch = 0)
            : weight(file.load_weight(p + ".weight", out, in, false, patch)),
              bias(file.load_weight(p + ".bias", out)) {}

        Floats forward(Backend &backend, std::span<const float> input) const {
            size_t rows = weight.rows;
            Floats output(input.size() / weight.columns * rows);
            backend.linear_batch(weight, input, output);
            for (size_t i = 0; i < output.size(); ++i) output[i] += bias.at(i % rows);
            return output;
        }
    };

    struct VisionLayerNorm {
        Weight weight, bias;
        VisionLayerNorm(ModelWeights &file, const std::string &p, size_t width)
            : weight(file.load_weight(p + ".weight", width)), bias(file.load_weight(p + ".bias", width)) {}

        void forward(std::span<float> x, float epsilon) const {
            auto width = weight.rows;
            for (size_t start = 0; start < x.size(); start += width) {
                auto row = x.subspan(start, width);
                float mean = std::accumulate(row.begin(), row.end(), 0.0f) / width;
                float sum = 0;
                for (float v : row) sum += (v - mean) * (v - mean);
                float scale = 1.0f / std::sqrt(sum / width + epsilon);
                for (size_t i = 0; i < width; ++i) row[i] = (row[i] - mean) * scale * weight.at(i) + bias.at(i);
            }
        }
    };

    struct VisionAttention {
        VisionLinear q, k, v, o;
        VisionAttention(ModelWeights &file, const std::string &p, size_t width)
            : q(file, p + "q_proj", width, width), k(file, p + "k_proj", width, width),
              v(file, p + "v_proj", width, width), o(file, p + "out_proj", width, width) {}

        Floats forward(Backend &backend, const Floats &x, size_t heads, size_t group) const {
            size_t width = q.weight.rows, dim = width / heads, n = x.size() / width;
            auto queries = q.forward(backend, x), keys = k.forward(backend, x), values = v.forward(backend, x);
            float scale = 1.0f / std::sqrt(static_cast<float>(dim));
            Floats mixed(x.size());
            backend.parallel_ranges(n * heads, [&](size_t begin, size_t end) {
                Floats score(group);
                for (size_t task = begin; task < end; ++task) {
                    size_t token = task / heads, head = task % heads;
                    size_t start = token / group * group * width + head * dim;
                    auto output = mixed.data() + token * width + head * dim;
                    const float *query = queries.data() + token * width + head * dim;
                    float maximum = -std::numeric_limits<float>::infinity();
                    for (size_t j = 0; j < group; ++j) {
                        const float *key = keys.data() + start + j * width;
                        score[j] = std::inner_product(query, query + dim, key, 0.0f) * scale;
                        maximum = std::max(maximum, score[j]);
                    }
                    float sum = 0;
                    for (float &s : score) sum += (s = std::exp(s - maximum));
                    for (size_t j = 0; j < group; ++j) {
                        float probability = score[j] / sum;
                        const float *value = values.data() + start + j * width;
                        for (size_t d = 0; d < dim; ++d) output[d] += probability * value[d];
                    }
                }
            });
            return o.forward(backend, mixed);
        }
    };

    struct VisionMLP {
        VisionLinear up, down;
        VisionMLP(ModelWeights &file, const std::string &p, size_t in, size_t inner, size_t out,
                  const std::string &first, const std::string &second)
            : up(file, p + first, in, inner), down(file, p + second, inner, out) {}

        Floats forward(Backend &backend, const Floats &x, bool approximate) const {
            auto h = up.forward(backend, x);
            for (float &v : h)
                v *= 0.5f * (1.0f + (approximate ? std::tanh(0.79788456f * (v + 0.044715f * v * v * v))
                                                 : std::erf(v * 0.70710678f)));
            return down.forward(backend, h);
        }
    };

    struct VisionLayer {
        VisionLayerNorm first, second;
        VisionAttention attention;
        VisionMLP mlp;
        VisionLayer(ModelWeights &file, const std::string &p, size_t width, size_t inner)
            : first(file, p + "layer_norm1", width), second(file, p + "layer_norm2", width),
              attention(file, p + "self_attn.", width), mlp(file, p + "mlp.", width, inner, width, "fc1", "fc2") {}

        void forward(Backend &backend, Floats &x, size_t heads, float epsilon) const {
            auto normalized = x;
            first.forward(normalized, epsilon);
            auto attn = attention.forward(backend, normalized, heads, x.size() / first.weight.rows);
            backend.add(x, attn);
            normalized = x;
            second.forward(normalized, epsilon);
            backend.add(x, mlp.forward(backend, normalized, true));
        }
    };

    class MiniCPMVisionEncoder {
        static constexpr auto tower = "model.vision_tower.";
        static constexpr auto merger = "model.vision_tower.vit_merger.";
        static constexpr auto projector = "model.merger.mlp.0.";
        size_t width_, inner_, heads_, patch_, side_, insert_;
        float epsilon_;
        VisionLinear patch_embedding_;
        Weight positions_;
        VisionLayerNorm post_, window_norm_, merge_norm_, projector_norm_;
        VisionAttention window_attention_;
        VisionMLP window_mlp_, projector_mlp_;
        std::vector<VisionLayer> layers_;

        static Floats group_patches(const Floats &x, size_t height, size_t width, size_t channels) {
            Floats grouped(x.size());
            for (size_t row = 0; row < height; ++row)
                for (size_t col = 0; col < width; ++col) {
                    size_t group = (row / 2) * (width / 2) + col / 2;
                    size_t index = 4 * group + 2 * (row % 2) + col % 2;
                    std::copy_n(x.data() + (row * width + col) * channels, channels, grouped.data() + index * channels);
                }
            return grouped;
        }

    public:
        MiniCPMVisionEncoder(ModelWeights &file, const Json &root)
            : MiniCPMVisionEncoder(file, root.at("vision_config"), root.at("text_config").at("hidden_size").integer(),
                                   root.at("insert_layer_id").integer()) {
            check(root.at("downsample_mode").string() == "16x", "Expected 16x MiniCPM-V downsampling");
        }

        MiniCPMVisionEncoder(ModelWeights &file, const Json &c, size_t text_width, size_t insert)
            : width_(c.at("hidden_size").integer()), inner_(c.at("intermediate_size").integer()),
              heads_(c.at("num_attention_heads").integer()), patch_(c.at("patch_size").integer()),
              side_(c.at("image_size").integer() / std::max(size_t{1}, patch_)), insert_(insert),
              epsilon_(c.at("layer_norm_eps").real()),
              patch_embedding_(file, std::string(tower) + "embeddings.patch_embedding", 3 * patch_ * patch_, width_, patch_),
              positions_(file.load_weight(std::string(tower) + "embeddings.position_embedding.weight", side_ * side_, width_)),
              post_(file, std::string(tower) + "post_layernorm", width_),
              window_norm_(file, std::string(merger) + "layer_norm1", width_),
              merge_norm_(file, std::string(merger) + "pre_norm", 4 * width_),
              projector_norm_(file, std::string(projector) + "pre_norm", 4 * width_),
              window_attention_(file, std::string(merger) + "self_attn.", width_),
              window_mlp_(file, merger, 4 * width_, 4 * inner_, width_, "linear_1", "linear_2"),
              projector_mlp_(file, projector, 4 * width_, 4 * width_, text_width, "linear_1", "linear_2") {
            size_t count = c.at("num_hidden_layers").integer();
            check(heads_ && width_ && width_ % heads_ == 0 && patch_ && side_ && insert_ < count &&
                      c.at("num_channels").integer() == 3 && c.at("hidden_act").string() == "gelu_pytorch_tanh",
                  "Unsupported MiniCPM-V vision config");
            for (size_t i = 0; i < count; ++i)
                layers_.emplace_back(file, std::string(tower) + "encoder.layers." + std::to_string(i) + ".", width_, inner_);
        }

        ImageFeatures encode_crop(Backend &backend, const RgbImage &image) const {
            size_t h = image.height / patch_, w = image.width / patch_;
            size_t area = patch_ * patch_;
            Floats patches(h * w * 3 * area);
            for (size_t r = 0; r < h * patch_; ++r)
                for (size_t c = 0; c < w * patch_; ++c) {
                    size_t base = ((r / patch_) * w + c / patch_) * 3 * area + r % patch_ * patch_ + c % patch_;
                    for (size_t channel = 0; channel < 3; ++channel)
                        patches[base + channel * area] =
                            image.pixels[(r * image.width + c) * 3 + channel] / 127.5f - 1.0f;
                }
            auto x = patch_embedding_.forward(backend, patches);
            for (size_t row = 0; row < h; ++row)
                for (size_t col = 0; col < w; ++col) {
                    size_t source = ((row * side_ / h) * side_ + col * side_ / w) * width_;
                    size_t target = (row * w + col) * width_;
                    for (size_t d = 0; d < width_; ++d) x[target + d] += positions_.at(source + d);
                }
            for (size_t i = 0; i < layers_.size(); ++i) {
                layers_[i].forward(backend, x, heads_, epsilon_);
                if (i == insert_) {
                    auto windows = group_patches(x, h, w, width_);
                    auto normalized = windows;
                    window_norm_.forward(normalized, epsilon_);
                    backend.add(windows, window_attention_.forward(backend, normalized, heads_, 4));
                    normalized = windows;
                    merge_norm_.forward(normalized, epsilon_);
                    x = window_mlp_.forward(backend, normalized, true);
                    for (size_t j = 0; j < x.size(); ++j) {
                        size_t base = j / width_ * 4 * width_ + j % width_;
                        x[j] += 0.25f * (windows[base] + windows[base + width_] +
                                        windows[base + 2 * width_] + windows[base + 3 * width_]);
                    }
                    h /= 2;
                    w /= 2;
                }
            }
            post_.forward(x, epsilon_);
            auto grouped = group_patches(x, h, w, width_);
            projector_norm_.forward(grouped, 1e-6f);
            return {h / 2, w / 2, projector_mlp_.forward(backend, grouped, false)};
        }
        EncodedImage encode(Backend &backend, RgbImage image, size_t max_slices) const {
            constexpr size_t target = 448;
            double aspect = static_cast<double>(image.width) / image.height;
            size_t area = image.width * image.height, target_area = target * target;
            size_t requested = std::min((area + target_area - 1) / target_area, max_slices);
            EncodedImage result;
            if (requested > 1) {
                double best = std::numeric_limits<double>::infinity();
                for (size_t n = std::max(size_t{2}, requested - 1); n <= std::min(max_slices, requested + 1); ++n)
                    for (size_t rows = 1; rows <= n; ++rows) {
                        if (n % rows) continue;
                        size_t cols = n / rows;
                        double error = std::abs(std::log(aspect) - std::log(static_cast<double>(cols) / rows));
                        if (error < best || (error == best && rows > result.rows)) {
                            best = error;
                            result.rows = rows;
                            result.columns = cols;
                        }
                    }
            }
            auto aligned = [&](size_t w, size_t h, bool upscale) {
                if (w * h > target_area || upscale) {
                    double ratio = static_cast<double>(w) / h;
                    h = static_cast<size_t>(target / std::sqrt(ratio));
                    w = static_cast<size_t>(h * ratio);
                }
                size_t step = 4 * patch_;
                w = step * std::max(size_t{1}, round_ratio(w, step));
                h = step * std::max(size_t{1}, round_ratio(h, step));
                check((h / patch_) * (w / patch_) <= 2048, "Image aspect ratio exceeds the CPU vision patch budget");
                return std::pair{w, h};
            };
            auto [w, h] = aligned(image.width, image.height, result.rows == 0);
            if (!result.rows) {
                result.crops.push_back(encode_crop(backend, resize_bicubic(std::move(image), w, h)));
                return result;
            }
            auto [tile_w, tile_h] = aligned(
                std::max(size_t{1}, round_ratio(image.width, result.columns)),
                std::max(size_t{1}, round_ratio(image.height, result.rows)), true);
            result.crops.push_back(encode_crop(backend, resize_bicubic(image, w, h)));
            auto refined = resize_bicubic(std::move(image), tile_w * result.columns, tile_h * result.rows);
            RgbImage tile{tile_w, tile_h, std::vector<uint8_t>(tile_w * tile_h * 3)};
            for (size_t row = 0; row < result.rows; ++row)
                for (size_t col = 0; col < result.columns; ++col) {
                    for (size_t y = 0; y < tile_h; ++y) {
                        size_t from = ((row * tile_h + y) * refined.width + col * tile_w) * 3;
                        std::copy_n(refined.pixels.data() + from, tile_w * 3, tile.pixels.data() + y * tile_w * 3);
                    }
                    result.crops.push_back(encode_crop(backend, tile));
                }
            return result;
        }
    };

    class HybridText final : public Decoder {
        struct TextLayer {
            using Attention = std::variant<DeltaAttention, GatedAttention>;
            Weight input_norm, post_norm;
            Attention attention;
            DenseMLP mlp;

            TextLayer(ModelWeights &file, const std::string &p, const Config &c, bool linear)
                : input_norm(load_offset_norm(file, p + "input_layernorm.weight", c.hidden)),
                  post_norm(load_offset_norm(file, p + "post_attention_layernorm.weight", c.hidden)),
                  attention(linear ? Attention(std::in_place_type<DeltaAttention>, file, p + "linear_attn.", c)
                                   : Attention(std::in_place_type<GatedAttention>, file, p + "self_attn.", c)),
                  mlp(file, p + "mlp.", c) {}
        };

        Config config_;
        std::shared_ptr<Backend> backend_;
        Weight embeddings_, norm_, head_;
        std::vector<TextLayer> layers_;
        Floats x_, normalized_, projected_, gate_, up_, logits_, decoded_, frequencies_, sin_, cos_, scores_;
        std::vector<size_t> rotary_axes_;
        std::optional<MiniCPMVisionEncoder> vision_encoder_;
        size_t image_encodes_ = 0, image_crops_ = 0, image_tokens_ = 0;

        void forward_token(BlockTable &state, size_t position, int token, bool need_logits) {
            const auto &c = config_;
            check(token >= 0 && static_cast<size_t>(token) < c.vocab, "Token ID out of range");
            std::array<size_t, 3> coords{position, position, position};
            bool visual_embedding = false;
            if (const auto &image = state.vision; image && position >= image->marker) {
                size_t origin = image->marker, offset = position - origin;
                const auto &canvas = *image->canvas;
                if (offset == 0) {
                    size_t halo = origin ? origin - 1 : 0;
                    coords = {origin, halo, halo};
                } else if (offset < canvas.positions.size()) {
                    const auto &entry = canvas.positions[offset];
                    coords = {origin, origin + entry.row, origin + entry.column};
                    if (entry.has_embedding()) {
                        const auto &crop = canvas.image->crops[entry.crop];
                        std::copy_n(crop.embeddings.data() + entry.patch * c.hidden, c.hidden, x_.data());
                        visual_embedding = true;
                    }
                } else {
                    coords.fill(origin + std::max(canvas.height, canvas.width) + 1 + offset - canvas.positions.size());
                }
            }
            if (!visual_embedding) backend_->embedding(embeddings_, token, x_);
            for (size_t i = 0; i < frequencies_.size(); ++i) {
                float angle = frequencies_[i] * static_cast<float>(coords[rotary_axes_[i]]);
                sin_[i] = std::sin(angle);
                cos_[i] = std::cos(angle);
            }
            size_t kv_layer = 0;
            for (size_t i = 0; i < layers_.size(); ++i) {
                const auto &layer = layers_[i];
                backend_->rms_forward(x_, layer.input_norm, c.epsilon, normalized_);
                if (const auto *delta = std::get_if<DeltaAttention>(&layer.attention))
                    delta->forward(*backend_, c, state, i, normalized_, projected_);
                else
                    std::get<GatedAttention>(layer.attention).forward(*backend_, c, state, kv_layer++, position, normalized_, projected_, sin_, cos_, scores_);
                backend_->add(x_, projected_);
                backend_->rms_forward(x_, layer.post_norm, c.epsilon, normalized_);
                layer.mlp.forward(*backend_, normalized_, projected_, gate_, up_);
                backend_->add(x_, projected_);
            }
            if (need_logits) {
                backend_->rms_forward(x_, norm_, c.epsilon, normalized_);
                backend_->linear(c.tied ? embeddings_ : head_, normalized_, logits_);
            }
        }

    public:
        HybridText(const Config &config, const fs::path &directory, size_t threads, size_t context)
            : HybridText(config, directory, make_backend(threads), context) {}
        HybridText(const Config &config, const fs::path &directory, std::shared_ptr<Backend> backend, size_t context)
            : config_(config), backend_(std::move(backend)), x_(config.hidden), normalized_(x_.size()), projected_(x_.size()),
              gate_(config.intermediate), up_(gate_.size()), logits_(config.vocab), frequencies_(config.rotary_dim / 2),
              sin_(frequencies_.size()), cos_(sin_.size()),
              scores_(context * std::min(size_t{2}, config.heads / config.kv_heads)) {
            rotary_axes_.resize(frequencies_.size());
            auto root = read_json(directory / "config.json");
            const auto &rope = root.at("text_config").at("rope_parameters");
            if (const auto *sections = rope.find("mrope_section")) {
                const auto &axes = sections->array();
                check(axes.size() == 3, "Invalid M-RoPE sections");
                for (size_t axis : {1u, 2u})
                    for (size_t i = axis; i < rotary_axes_.size() && i / 3 < axes[axis].integer(); i += 3)
                        rotary_axes_[i] = axis;
            }
            ModelWeights file(directory);
            embeddings_ = file.load_weight("model.language_model.embed_tokens.weight", config.vocab, config.hidden);
            norm_ = load_offset_norm(file, "model.language_model.norm.weight", config.hidden);
            if (!config.tied) head_ = file.load_weight("lm_head.weight", config.vocab, config.hidden);
            layers_.reserve(config.layers);
            for (size_t i = 0; i < config.layers; ++i)
                layers_.emplace_back(file, "model.language_model.layers." + std::to_string(i) + ".",
                                     config, config.linear_layers[i]);
            for (size_t i = 0; i < frequencies_.size(); ++i)
                frequencies_[i] = std::pow(config.theta, -static_cast<float>(i) / frequencies_.size());
        }

        void load_vision_encoder(const fs::path &directory, const Json &root) {
            if (!vision_encoder_) {
                ModelWeights weights(directory);
                vision_encoder_.emplace(weights, root);
            }
        }

        std::shared_ptr<const EncodedImage> encode_image(const fs::path &directory, const Json &root, RgbImage image, size_t max_slices) {
            load_vision_encoder(directory, root);
            auto result = std::make_shared<const EncodedImage>(vision_encoder_->encode(*backend_, std::move(image), max_slices));
            image_crops_ += result->crops.size();
            for (const auto &crop : result->crops) image_tokens_ += crop.height * crop.width;
            ++image_encodes_;
            return result;
        }
        void print_image_stats(std::ostream &out) const {
            out << " image_encodes=" << image_encodes_ << " image_crops=" << image_crops_
                << " image_tokens=" << image_tokens_;
        }

        std::span<const float> forward_prefill(BlockTable &state, std::span<const int> tokens, bool need_logits) override {
            for (size_t i = 0; i < tokens.size(); ++i)
                forward_token(state, state.position() + i, tokens[i], need_logits && i + 1 == tokens.size());
            return need_logits ? std::span<const float>(logits_) : std::span<const float>{};
        }
        std::span<const float> forward_decode(std::span<BlockTable *const> states, std::span<const int> tokens) override {
            decoded_.clear();
            for (size_t i = 0; i < tokens.size(); ++i) {
                auto logits = forward_prefill(*states[i], tokens.subspan(i, 1), true);
                decoded_.insert(decoded_.end(), logits.begin(), logits.end());
            }
            return decoded_;
        }
    };

    using HybridTextModel = HybridText;

    struct Sampling {
        float temperature = 0.6f;
        size_t top_k = 20;
        float top_p = 0.95f;
    };

    class Sampler {
        Sampling config_;
        Tokens candidates_;
        Floats weights_;

    public:
        Sampler(Sampling config, const std::vector<bool> &known) : config_(config) {
            for (size_t i = 0; i < known.size(); ++i)
                if (known[i]) candidates_.push_back(static_cast<int>(i));
            check(!candidates_.empty(), "No tokens available for sampling");
        }
        int forward(std::span<const float> logits, std::mt19937 &random) {
            auto higher = [&](int a, int b) {
                return logits[a] == logits[b] ? a < b : logits[a] > logits[b];
            };
            size_t k = std::min(config_.top_k, candidates_.size());
            if (config_.temperature == 0) return *std::min_element(candidates_.begin(), candidates_.end(), higher);
            std::partial_sort(candidates_.begin(), candidates_.begin() + k, candidates_.end(), higher);
            weights_.resize(k);
            float maximum = logits[candidates_.front()];
            check(std::isfinite(maximum), "Model produced non-finite logits");
            float sum = 0;
            for (size_t i = 0; i < k; ++i) {
                weights_[i] = std::exp((logits[candidates_[i]] - maximum) / config_.temperature);
                sum += weights_[i];
            }
            size_t kept = 0;
            float cumulative = 0;
            do {
                cumulative += weights_[kept++];
            } while (kept < k && cumulative < sum * config_.top_p);
            auto distribution = std::discrete_distribution<size_t>(weights_.begin(), weights_.begin() + kept);
            return candidates_[distribution(random)];
        }
    };

    class Utf8Output {
        std::string pending_;

    public:
        std::string push(std::string_view text, bool finish = false) {
            pending_.append(text);
            std::string output;
            size_t i = 0;
            while (i < pending_.size()) {
                size_t width = 1 + utf8_continuations(static_cast<unsigned char>(pending_[i]));
                if (!finish && pending_.size() - i < width) break;
                append_utf8(output, next_utf8(pending_, i));
            }
            pending_.erase(0, i);
            return output;
        }
    };

    std::string_view trim_ascii_space(std::string_view text) {
        size_t first = text.find_first_not_of(" \t\r\n");
        if (first == std::string_view::npos) return {};
        return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
    }

    void append_tokens(Tokens &tokens, std::span<const int> suffix) {
        tokens.insert(tokens.end(), suffix.begin(), suffix.end());
    }

    class ChatTemplate {
        const Tokenizer &tokenizer_;
        Architecture architecture_;
        int qwen_start_ = -1;
        Tokens start_, stop_, qwen_assistant_, thinking_assistant_, newline_;
        bool thinking_;
        Tokens qwen_message(std::string_view header, std::string_view body, bool tool_xml = false) const {
            std::string content(header);
            if (architecture_ == Architecture::minicpmv) body = trim_ascii_space(body);
            content.append(body);
            Tokens result{qwen_start_};
            append_tokens(result, tokenizer_.encode(content, architecture_ == Architecture::minicpmv && header.starts_with("assistant\n<think>"), tool_xml));
            return end_message(std::move(result));
        }
        Tokens end_message(Tokens tokens) const {
            tokens.push_back(stop_.front());
            append_tokens(tokens, newline_);
            return tokens;
        }
        static std::string olmoe_prompt(std::string_view user) {
            std::string text = "<|user|>\n";
            text.append(user);
            text += "\n<|assistant|>\n";
            return text;
        }

    public:
        ChatTemplate(const Tokenizer &tokenizer, const Config &config, bool thinking = false)
            : tokenizer_(tokenizer), architecture_(config.architecture), newline_(tokenizer.encode("\n")), thinking_(thinking) {
            if (architecture_ == Architecture::olmoe) {
                check(config.eos_token == tokenizer_.special("|||IP_ADDRESS|||"), "OLMoE instruct template requires its BOS/EOS marker");
                start_ = stop_ = {config.eos_token};
            } else {
                qwen_start_ = tokenizer_.special("<|im_start|>");
                int message_end = tokenizer_.special("<|im_end|>");
                if (architecture_ == Architecture::minicpm5) {
                    check(config.bos_token == tokenizer_.special("<s>") && std::find(config.eos_tokens.begin(), config.eos_tokens.end(), message_end) != config.eos_tokens.end(), "MiniCPM5 requires its ChatML and BOS markers");
                    start_ = {config.bos_token};
                    stop_ = {message_end};
                    for (int id : config.eos_tokens)
                        if (id != message_end) stop_.push_back(id);
                } else {
                    stop_ = {message_end, tokenizer_.special("<|endoftext|>")};
                }
                thinking_assistant_ = {qwen_start_};
                append_tokens(thinking_assistant_, tokenizer_.encode(
                    architecture_ == Architecture::qwen3 ? "assistant\n" : "assistant\n<think>\n", true));
                qwen_assistant_ = {qwen_start_};
                append_tokens(qwen_assistant_, tokenizer_.encode("assistant\n<think>\n\n</think>\n\n", true));
            }
        }
        const Tokens &start_tokens() const { return start_; }
        const Tokens &stop_tokens() const { return stop_; }
        Tokens pending_turn(std::string_view user, std::optional<bool> thinking = {}) const {
            if (architecture_ == Architecture::olmoe) return tokenizer_.encode(olmoe_prompt(user));
            auto tokens = qwen_message("user\n", user);
            append_tokens(tokens, assistant_start(thinking));
            return tokens;
        }
        Tokens system_message(const std::string &text) const {
            if (text.empty()) return {};
            if (architecture_ == Architecture::olmoe) return tokenizer_.encode("<|system|>\n" + text + "\n");
            return qwen_message("system\n", text);
        }
        bool supports_tools() const { return architecture_ == Architecture::minicpm5; }
        Tokens tool_system(const std::optional<std::string> &instruction, const std::string &tools) const {
            if (!instruction) return qwen_message("system\n", tools, true);
            constexpr auto marker = "<tool_def_sep>"sv;
            std::string text = *instruction;
            auto pos = text.find(marker);
            if (pos == std::string::npos) text.append("\n\n").append(tools);
            while (pos != std::string::npos) {
                text.replace(pos, marker.size(), tools);
                pos = text.find(marker, pos + tools.size());
            }
            return qwen_message("system\n", text, true);
        }
        Tokens tool_user(std::string_view text) const { return qwen_message("user\n", text); }
        Tokens tool_results(std::string_view text) const { return qwen_message("user", text, true); }
        Tokens tool_assistant(std::string_view text) const { return qwen_message("assistant\n", text, true); }
        bool supports_thinking() const { return architecture_ != Architecture::olmoe; }
        bool prefills_think() const { return architecture_ == Architecture::minicpm5 || architecture_ == Architecture::minicpmv; }
        const Tokens &assistant_start(std::optional<bool> thinking = {}) const {
            return thinking.value_or(thinking_) ? thinking_assistant_ : qwen_assistant_;
        }
        bool thinking() const { return thinking_; }
        Tokens assistant_message(std::string_view answer) const {
            return qwen_message(architecture_ == Architecture::minicpmv ? "assistant\n<think>\n\n</think>\n\n" : "assistant\n", answer);
        }
        Tokens image_message(std::string_view user, const Json &config, ImageCanvas &canvas, size_t &marker) const {
            Tokens tokens{qwen_start_};
            append_tokens(tokens, tokenizer_.encode("user\n<image_id>0</image_id>", true));
            marker = tokens.size();
            auto special = [&](const std::string &key) {
                auto id = config.at(key).integer();
                check(id < tokenizer_.known().size() && tokenizer_.known()[id], "Invalid image token ID");
                return static_cast<int>(id);
            };
            const auto &image = *canvas.image;
            const auto &thumb = image.crops.front();
            size_t tile_h = image.rows ? image.crops[1].height : 0;
            size_t tile_w = image.rows ? image.crops[1].width : 0;
            canvas.height = image.rows ? image.rows * tile_h : thumb.height;
            canvas.width = image.columns ? image.columns * tile_w : thumb.width;
            constexpr size_t no_crop = std::numeric_limits<size_t>::max();
            auto marker_token = [&](int id, size_t row, size_t col) {
                tokens.push_back(id);
                canvas.positions.push_back({row, col, no_crop, 0});
            };
            auto visual_token = special("image_token_id");
            auto emit_crop = [&](size_t index, size_t top, size_t left, size_t height, size_t width) {
                const auto &crop = image.crops[index];
                for (size_t row = 0; row < crop.height; ++row)
                    for (size_t col = 0; col < crop.width; ++col) {
                        tokens.push_back(visual_token);
                        canvas.positions.push_back({
                            top + round_ratio(row * (height - 1), std::max(size_t{1}, crop.height - 1)),
                            left + round_ratio(col * (width - 1), std::max(size_t{1}, crop.width - 1)),
                            index, row * crop.width + col});
                    }
            };
            marker_token(special("image_start_id"), 0, 0);
            emit_crop(0, 0, 0, canvas.height, canvas.width);
            marker_token(special("image_end_id"), canvas.height, canvas.width);
            for (size_t row = 0; row < image.rows; ++row) {
                for (size_t col = 0; col < image.columns; ++col) {
                    size_t top = row * tile_h, left = col * tile_w;
                    marker_token(special("slice_start_id"), top, left);
                    emit_crop(1 + row * image.columns + col, top, left, tile_h, tile_w);
                    marker_token(special("slice_end_id"), top + tile_h - 1, left + tile_w - 1);
                }
                if (row + 1 < image.rows)
                    for (int token : newline_) marker_token(token, (row + 1) * tile_h - 1, canvas.width);
            }
            for (int token : newline_) marker_token(token, 0, 0);
            append_tokens(tokens, tokenizer_.encode(trim_ascii_space(user)));
            return end_message(std::move(tokens));
        }

        Tokens complete_turn(std::string_view user, std::string_view answer) const {
            if (architecture_ == Architecture::olmoe) {
                auto text = olmoe_prompt(user);
                text.append(answer);
                return end_message(tokenizer_.encode(text));
            }
            auto tokens = qwen_message("user\n", user);
            append_tokens(tokens, assistant_message(answer));
            return tokens;
        }
        Tokens prompt(std::string_view user) const {
            auto tokens = start_;
            append_tokens(tokens, pending_turn(user));
            return tokens;
        }
    };

    enum class FinishReason { eos, max_tokens, context_limit, cancelled };

    struct SessionPrefix {
        Tokens tokens;
        std::unique_ptr<BlockTable> table;
        void reset() {
            tokens.clear();
            table.reset();
        }
    };

    struct Sequence {
        BlockTable block_table;
        Tokens tokens;
        size_t prompt_size, remaining, completion_tokens = 0;
        std::mt19937 random;
        std::weak_ptr<SessionPrefix> session_prefix;
        std::optional<BlockTable::RecurrentState> prompt_state;
        Utf8Output utf8;
        std::string answer;
        std::function<void(std::string_view)> stream;
        bool done = false, decode_tool_xml = false, prefilled_think = false;
        FinishReason reason;
        Sequence(BlockManager &pool, Tokens prompt, size_t limit, std::mt19937 rng, FinishReason limit_reason)
            : block_table(pool), tokens(std::move(prompt)), prompt_size(tokens.size()), remaining(limit), random(std::move(rng)), reason(limit_reason) {}
        void commit_tokens(size_t count) {
            for (size_t i = 0; i < count; ++i) block_table.commit_token(tokens);
            if (block_table.position() == prompt_size && !session_prefix.expired())
                prompt_state = block_table.recurrent();
        }
        std::string_view final_answer() const {
            auto text = std::string_view(answer);
            if (!text.starts_with("<think>")) return text;
            auto end = text.find("</think>");
            if (end == text.npos) return {};
            text.remove_prefix(end + 8);
            while (text.starts_with('\n')) text.remove_prefix(1);
            return text;
        }
        void emit(std::string text) {
            if (stream && !text.empty()) stream(text);
            answer += text;
        }
    };

    struct EngineStats {
        size_t requests = 0, steps = 0, evaluated = 0, reused = 0, preemptions = 0, peak_active = 0;
        size_t decode_batches = 0, prefill_chunks = 0, max_prefill_chunk = 0;
        size_t session_reused = 0, session_evictions = 0;
    };

    using Request = std::shared_ptr<Sequence>;

    class Scheduler {
        static constexpr size_t max_microbatch = 64;
        BlockManager &pool_;
        size_t context_, max_active_, token_budget_;
        std::list<Request> waiting_, preempted_, active_;
        std::vector<Sequence *> decode_batch_;
        EngineStats stats_;
        static constexpr size_t max_idle_prefixes = 4;
        std::deque<std::weak_ptr<SessionPrefix>> idle_prefixes_;

        bool evict_idle_prefix() {
            while (!idle_prefixes_.empty()) {
                auto prefix = idle_prefixes_.front().lock();
                idle_prefixes_.pop_front();
                if (prefix && prefix->table) {
                    prefix->reset();
                    ++stats_.session_evictions;
                    return true;
                }
            }
            return false;
        }

        void restore_prefix(Sequence &request) {
            auto prefix = request.session_prefix.lock();
            if (!prefix || !prefix->table) return;
            std::erase_if(idle_prefixes_, [&](const auto &entry) { return entry.lock() == prefix; });
            if (prefix->tokens.size() < request.tokens.size() &&
                std::equal(prefix->tokens.begin(), prefix->tokens.end(), request.tokens.begin())) {
                request.block_table.swap_state(*prefix->table);
                stats_.session_reused += request.block_table.position();
                stats_.reused += request.block_table.position();
            }
            prefix->reset();
        }

        void preempt(std::list<Request>::iterator victim) {
            (*victim)->block_table.reset();
            (*victim)->prompt_state.reset();
            preempted_.splice(preempted_.begin(), active_, victim);
            ++stats_.preemptions;
        }

    public:
        Scheduler(BlockManager &pool, size_t context, size_t max_active, size_t token_budget)
            : pool_(pool), context_(context), max_active_(max_active), token_budget_(token_budget) {
            check(pool_.capacity() >= BlockManager::pages_for(context_), "KV pool must hold one sequence at the configured context limit");
            check(max_active_ > 0 && token_budget_ >= max_active_, "--batch-tokens must be at least --batch-size");
        }
        size_t context() const { return context_; }
        const EngineStats &stats() const { return stats_; }
        bool is_finished() const { return waiting_.empty() && active_.empty() && preempted_.empty(); }
        Request add_request(Tokens prompt, size_t max_tokens, std::mt19937 random) {
            check(!prompt.empty() && prompt.size() < context_, "Input exceeds the context budget");
            size_t limit = std::min(max_tokens, context_ - prompt.size());
            check(limit != 0, "A request must allow at least one output token");
            auto reason = limit == context_ - prompt.size() ? FinishReason::context_limit : FinishReason::max_tokens;
            auto request = std::make_shared<Sequence>(pool_, std::move(prompt), limit, std::move(random), reason);
            waiting_.push_back(request);
            ++stats_.requests;
            return request;
        }
        void finish(Sequence &request) {
            auto prefix = request.session_prefix.lock();
            if (prefix && request.prompt_state) {
                request.block_table.keep_prefix(request.prompt_size, std::move(*request.prompt_state));
                prefix->tokens.assign(request.tokens.begin(), request.tokens.begin() + request.prompt_size);
                prefix->table = std::make_unique<BlockTable>(pool_);
                prefix->table->swap_state(request.block_table);
                std::erase_if(idle_prefixes_, [&](const auto &entry) {
                    auto saved = entry.lock();
                    return !saved || saved == prefix || !saved->table;
                });
                if (idle_prefixes_.size() >= max_idle_prefixes) evict_idle_prefix();
                idle_prefixes_.push_back(prefix);
            }
            request.prompt_state.reset();
            request.block_table.reset();
            request.done = true;
            waiting_.splice(waiting_.begin(), preempted_);
        }
        void cancel(const Request &request) {
            if (!active_.remove(request) && !waiting_.remove(request) && !preempted_.remove(request)) return;
            request->reason = FinishReason::cancelled;
            request->prompt_state.reset(); // Never cache a cancelled turn.
            finish(*request);
        }
        template <class RunPrefill, class RunDecode>
        bool schedule(RunPrefill run_prefill, RunDecode run_decode) {
            while (active_.size() < max_active_ && !waiting_.empty()) {
                restore_prefix(*waiting_.front());
                active_.splice(active_.end(), waiting_, waiting_.begin());
            }
            if (active_.empty()) return false;
            ++stats_.steps;
            stats_.peak_active = std::max(stats_.peak_active, active_.size());
            size_t remaining = token_budget_;
            size_t slots = active_.size();
            for (auto current = active_.begin(); current != active_.end();) {
                auto end = current;
                decode_batch_.clear();
                while (end != active_.end() && decode_batch_.size() < max_microbatch) {
                    auto &lane = **end;
                    if (lane.block_table.position() == 0 || lane.block_table.position() + 1 != lane.tokens.size() ||
                        !lane.block_table.try_append_block())
                        break;
                    decode_batch_.push_back(&lane);
                    ++end;
                }
                size_t lanes = decode_batch_.size();
                if (lanes > 1) {
                    run_decode(decode_batch_);
                    for (size_t i = 0; i < lanes; ++i) {
                        auto &lane = **current;
                        if (lane.done) current = active_.erase(current);
                        else ++current;
                    }
                    stats_.evaluated += lanes;
                    ++stats_.decode_batches;
                    slots -= lanes;
                    remaining -= lanes;
                    continue;
                }
                auto &request = **current;
                size_t allowance = remaining / slots--;
                bool suspended = false;
                while (allowance > 0) {
                    stats_.reused += request.block_table.reuse_cached_blocks(request.tokens);
                    while (!request.block_table.try_append_block()) {
                        if (evict_idle_prefix()) continue;
                        auto victim = std::prev(active_.end());
                        check(victim != active_.begin(), "KV pool cannot advance one request");
                        suspended = victim == current;
                        preempt(victim);
                        if (suspended) break;
                    }
                    if (suspended) break;
                    size_t position = request.block_table.position();
                    size_t end_position = request.tokens.size();
                    if (position < request.prompt_size && !request.session_prefix.expired())
                        end_position = request.prompt_size;
                    size_t count = request.block_table.reserve_tokens(
                        std::min({allowance, max_microbatch, end_position - position}));
                    allowance -= count;
                    remaining -= count;
                    stats_.evaluated += count;
                    if (count > 1) {
                        ++stats_.prefill_chunks;
                        stats_.max_prefill_chunk = std::max(stats_.max_prefill_chunk, count);
                    }
                    if (run_prefill(request, count)) break;
                }
                if (suspended) break;
                if (request.done) current = active_.erase(current);
                else ++current;
            }
            return true;
        }
    };

    class ModelRunner {
        Decoder &model_;
        Sampler &sampler_;
        std::vector<BlockTable *> lanes_;
        Tokens tokens_, sampled_;

    public:
        ModelRunner(Decoder &model, Sampler &sampler) : model_(model), sampler_(sampler) {}
        std::optional<int> run_prefill(Sequence &request, size_t count) {
            size_t position = request.block_table.position();
            bool last = position + count == request.tokens.size();
            auto input = std::span<const int>(request.tokens).subspan(position, count);
            auto logits = model_.forward_prefill(request.block_table, input, last);
            request.commit_tokens(count);
            if (last) return sampler_.forward(logits, request.random);
            return std::nullopt;
        }
        std::span<const int> run_decode(std::span<Sequence *const> batch) {
            lanes_.clear();
            tokens_.clear();
            sampled_.clear();
            for (auto *request : batch) {
                lanes_.push_back(&request->block_table);
                tokens_.push_back(request->tokens.back());
            }
            auto logits = model_.forward_decode(lanes_, tokens_);
            size_t vocab = logits.size() / batch.size();
            for (size_t i = 0; i < batch.size(); ++i) {
                auto &request = *batch[i];
                request.commit_tokens(1);
                sampled_.push_back(sampler_.forward(logits.subspan(i * vocab, vocab), request.random));
            }
            return sampled_;
        }
    };

    class LLMEngine {
        Scheduler scheduler_;
        ModelRunner runner_;
        const Tokenizer &tokenizer_;
        Tokens stop_;
        void finish(Sequence &request) {
            request.emit(request.utf8.push({}, true));
            scheduler_.finish(request);
        }
        void postprocess(Sequence &request, int token) {
            if (std::find(stop_.begin(), stop_.end(), token) != stop_.end()) {
                request.reason = FinishReason::eos;
                finish(request);
            } else {
                ++request.completion_tokens;
                auto &piece = request.decode_tool_xml ? tokenizer_.decode_tool(token) : tokenizer_.decode(token);
                if (request.prefilled_think && request.completion_tokens == 1) request.emit("<think>\n");
                request.emit(request.utf8.push(piece));
                if (--request.remaining == 0) finish(request);
                else request.tokens.push_back(token);
            }
        }

    public:
        LLMEngine(BlockManager &pool, Decoder &model, const Tokenizer &tokenizer,
                  Sampler &sampler, const Tokens &stop, size_t context, size_t max_active, size_t token_budget)
            : scheduler_(pool, context, max_active, token_budget), runner_(model, sampler),
              tokenizer_(tokenizer), stop_(stop) {}
        size_t context() const { return scheduler_.context(); }
        const EngineStats &stats() const { return scheduler_.stats(); }
        bool is_finished() const { return scheduler_.is_finished(); }
        Request add_request(Tokens prompt, size_t max_tokens, std::mt19937 random) {
            return scheduler_.add_request(std::move(prompt), max_tokens, std::move(random));
        }
        void cancel(const Request &request) { scheduler_.cancel(request); }
        bool step() {
            return scheduler_.schedule(
                [&](Sequence &request, size_t count) {
                    auto token = runner_.run_prefill(request, count);
                    if (token) postprocess(request, *token);
                    return token.has_value();
                },
                [&](std::span<Sequence *const> batch) {
                    auto tokens = runner_.run_decode(batch);
                    for (size_t i = 0; i < batch.size(); ++i) postprocess(*batch[i], tokens[i]);
                });
        }
        std::vector<std::string> generate(std::vector<Tokens> prompts, size_t max_tokens, uint32_t seed, bool prefilled_think = false) {
            std::vector<Request> requests;
            requests.reserve(prompts.size());
            for (auto &prompt : prompts) {
                requests.push_back(add_request(std::move(prompt), max_tokens, std::mt19937(seed++)));
                requests.back()->prefilled_think = prefilled_think;
            }
            while (!is_finished()) {
                if (!step()) fail("Generation cannot make progress");
            }
            std::vector<std::string> answers;
            answers.reserve(requests.size());
            for (auto &request : requests) answers.push_back(std::move(request->answer));
            return answers;
        }
    };

    class Chat {
        const ChatTemplate &template_;
        LLMEngine &engine_;
        std::mt19937 random_;
        std::vector<Tokens> history_;
        size_t trim_ = 0;
        std::shared_ptr<SessionPrefix> prefix_;
        struct ImageContext {
            Tokens message;
            BlockTable::VisionInput input;
        };
        std::optional<ImageContext> image_;

    public:
        Chat(const ChatTemplate &chat_template, LLMEngine &engine, uint32_t seed, bool cache_prefix = false)
            : template_(chat_template), engine_(engine), random_(seed),
              prefix_(cache_prefix ? std::make_shared<SessionPrefix>() : nullptr) {}
        void reset() {
            history_.clear();
            image_.reset();
            if (prefix_) prefix_->reset();
        }
        Request submit_image(std::string_view user, size_t max_tokens,
                             std::function<void(std::string_view)> stream, const Json &config,
                             std::shared_ptr<const EncodedImage> features, std::span<const int> system = {},
                             std::optional<bool> thinking = {}) {
            check(history_.empty() && !image_, "An image must start a new session. Reset this session first.");
            size_t marker = 0;
            auto canvas = std::make_shared<ImageCanvas>(ImageCanvas{0, 0, std::move(features), {}});
            auto message = template_.image_message(user, config, *canvas, marker);
            marker += template_.start_tokens().size() + system.size();
            auto request = submit_turn(template_.assistant_start(thinking), max_tokens, std::move(stream), system, message);
            if (!request) return {};
            BlockTable::VisionInput vision{marker, std::move(canvas)};
            request->block_table.vision = vision;
            image_.emplace(ImageContext{std::move(message), std::move(vision)});
            return request;
        }
        bool is_empty() const { return history_.empty() && !image_; }
        Request submit_reply(std::string_view user, size_t max_tokens, std::function<void(std::string_view)> stream) {
            return submit_turn(template_.pending_turn(user), max_tokens, std::move(stream));
        }
        Request submit_turn(Tokens turn, size_t max_tokens, std::function<void(std::string_view)> stream,
                            std::span<const int> system = {}, std::span<const int> exchange = {}) {
            const auto &start = template_.start_tokens();
            size_t context = engine_.context();
            size_t prompt_size = start.size() + system.size() + exchange.size() + turn.size() +
                                 (image_ ? image_->message.size() : 0);
            if (prompt_size >= context) return {};
            size_t reserved = std::min({max_tokens, context / 4, context - prompt_size});
            size_t first = history_.size();
            while (first > 0) {
                const auto &previous = history_[first - 1];
                size_t length = previous.size();
                if (length > context - reserved - prompt_size) break;
                prompt_size += length;
                --first;
            }
            trim_ = first;
            Tokens prompt;
            prompt.reserve(prompt_size);
            append_tokens(prompt, start);
            append_tokens(prompt, system);
            if (image_) append_tokens(prompt, image_->message);
            for (const auto &previous : std::span(history_).subspan(first)) append_tokens(prompt, previous);
            append_tokens(prompt, exchange);
            append_tokens(prompt, turn);
            auto request = engine_.add_request(std::move(prompt), max_tokens, random_);
            if (image_) request->block_table.vision = image_->input;
            request->prefilled_think = template_.thinking() && template_.prefills_think();
            request->session_prefix = prefix_;
            request->stream = std::move(stream);
            return request;
        }
        void complete_exchange(Tokens tokens, const Sequence &request) {
            history_.erase(history_.begin(), history_.begin() + trim_);
            random_ = request.random;
            if (!tokens.empty()) history_.push_back(std::move(tokens));
        }
        void complete_reply(std::string_view user, const Sequence &request, bool attached_image = false) {
            complete_exchange(attached_image ? template_.assistant_message(request.final_answer()) : template_.complete_turn(user, request.final_answer()), request);
        }
        void wait(const Request &request) {
            while (!request->done) check(engine_.step(), "Generation cannot make progress");
        }
        std::optional<FinishReason> generate_reply(std::string_view user, size_t max_tokens, std::function<void(std::string_view)> stream) {
            auto request = submit_reply(user, max_tokens, std::move(stream));
            if (!request) return std::nullopt;
            wait(request);
            complete_reply(user, *request);
            return request->reason;
        }
    };

    struct Options {
        fs::path model;
        size_t threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
        size_t context = 2048, max_tokens = 256;
        size_t kv_mib = 0, batch_size = 0, batch_tokens = 32, max_slices = 9;
        std::string batch_file, image_file;
        std::optional<std::string> prompt;
        bool stats = false, stdio = false, session_cache = true, warmup = true, thinking = false;
        Sampling sampling;
        uint32_t seed = 42;
    };

    size_t parse_count(std::string_view text, size_t minimum, size_t maximum, std::string_view name) {
        size_t value = 0;
        auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        check(error == std::errc{} && end == text.data() + text.size() && value >= minimum && value <= maximum,
              "Invalid value for " + std::string(name));
        return value;
    }

    fs::path utf8_path(std::string_view text) {
        std::u8string path;
        for (unsigned char byte : text) path.push_back(static_cast<char8_t>(byte));
        return fs::path(path);
    }

    Options parse_options(int argc, char **argv) {
        Options result;
        result.model = utf8_path(argv[1]);
        constexpr struct CountOption {
            std::string_view name;
            size_t Options::*field;
            size_t minimum, maximum;
        } counts[] = {
            {"--threads", &Options::threads, 1, 256},
            {"--context", &Options::context, 16, 1'000'000},
            {"--max-tokens", &Options::max_tokens, 1, 1'000'000},
            {"--kv-mib", &Options::kv_mib, 1, 65'536},
            {"--batch-size", &Options::batch_size, 1, 256},
            {"--batch-tokens", &Options::batch_tokens, 1, 1'000'000},
            {"--max-slices", &Options::max_slices, 0, 9},
        };
        for (int i = 2; i < argc; ++i) {
            std::string_view name = argv[i];
            if (name == "--thinking" || name == "--no-thinking") {
                result.thinking = name == "--thinking";
                continue;
            }
            if (name == "--stdio" || name == "--stats" || name == "--no-session-cache" || name == "--no-warmup") {
                if (name == "--stdio") result.stdio = true;
                else if (name == "--stats") result.stats = true;
                else if (name == "--no-warmup") result.warmup = false;
                else result.session_cache = false;
                continue;
            }
            check(++i < argc, "Missing value for " + std::string(name));
            std::string_view value = argv[i];
            auto option = std::find_if(std::begin(counts), std::end(counts),
                                       [&](auto entry) { return entry.name == name; });
            if (option != std::end(counts))
                result.*(option->field) = parse_count(value, option->minimum, option->maximum, name);
            else if (name == "--image" || name == "--batch") {
                bool image = name == "--image";
                check(!value.empty(), image ? "--image requires a filename" : "--batch requires a filename or -");
                (image ? result.image_file : result.batch_file) = value;
            } else if (name == "--prompt")
                result.prompt = value;
            else if (name == "--seed") result.seed = static_cast<uint32_t>(parse_count(value, 0, UINT32_MAX, name));
            else if (name == "--temperature") {
                std::string text(value);
                size_t parsed = 0;
                float temperature = std::stof(text, &parsed);
                check(parsed == text.size() && std::isfinite(temperature) && temperature >= 0,
                      "Invalid value for --temperature");
                result.sampling.temperature = temperature;
            } else
                fail("Unknown flag " + std::string(name));
        }
        if (!result.batch_size) result.batch_size = result.stdio ? 1 : 4;
        return result;
    }

    void generate_batch(std::istream &input, std::ostream &output, LLMEngine &engine,
                        const ChatTemplate &chat_template, const Options &opts) {
        std::vector<Tokens> prompts;
        size_t line = 0;
        for (std::string text; std::getline(input, text);) {
            ++line;
            if (!text.empty() && text.back() == '\r') text.pop_back();
            if (text.empty()) continue;
            auto prompt = chat_template.prompt(text);
            check(prompt.size() < engine.context(),
                  "Input exceeds the context budget on batch line " + std::to_string(line));
            prompts.push_back(std::move(prompt));
        }
        check(input.eof() && !input.bad(), "Cannot read batch prompts");
        auto answers = engine.generate(std::move(prompts), opts.max_tokens, opts.seed, opts.thinking && chat_template.prefills_think());
        for (size_t i = 0; i < answers.size(); ++i) output << '[' << i + 1 << "] " << answers[i] << '\n';
    }

    void run_interactive_chat(std::istream &input, std::ostream &output, Chat &chat, size_t max_tokens, std::string_view model_name) {
        for (std::string text; output << "You> " << std::flush, std::getline(input, text);) {
            if (!text.empty() && text.back() == '\r') text.pop_back();
            if (text == "/quit") break;
            if (text == "/reset") {
                chat.reset();
                continue;
            }
            if (text.empty()) continue;
            output << model_name << "> " << std::flush;
            auto result = chat.generate_reply(text, max_tokens, [&](std::string_view delta)
            { output << delta << std::flush; });
            if (!result) output << "Input exceeds the context budget. Shorten the message.";
            output << '\n';
        }
    }

    std::string quote_json(std::string_view text) {
        std::string result = "\"";
        constexpr std::string_view hex = "0123456789abcdef";
        for (unsigned char c : text) {
            if (c < 32) {
                result += "\\u00";
                result += hex[c >> 4];
                result += hex[c & 15];
            } else {
                if (c == '"' || c == '\\') result += '\\';
                result += static_cast<char>(c);
            }
        }
        return result + '"';
    }

    std::string_view finish_reason_name(FinishReason reason) {
        switch (reason) {
        case FinishReason::cancelled: return "cancelled";
        case FinishReason::eos: return "eos";
        case FinishReason::max_tokens: return "max_tokens";
        case FinishReason::context_limit: return "context_limit";
        }
        fail("Unknown finish reason");
    }
    void append_json_field(std::string &fields, std::string_view key, std::string_view value) {
        if (!fields.empty()) fields += ',';
        fields += quote_json(key) + ':';
        fields += value;
    }

    std::string dump_json(const Json &json) {
        if (const auto *text = std::get_if<std::string>(&json.value)) return quote_json(*text);
        if (const auto *number = std::get_if<Number>(&json.value)) return number->text;
        if (const auto *value = std::get_if<bool>(&json.value)) return *value ? "true" : "false";
        if (std::holds_alternative<std::nullptr_t>(json.value)) return "null";
        std::string result;
        if (const auto *array = std::get_if<Json::Array>(&json.value)) {
            for (const auto &item : *array) {
                if (!result.empty()) result += ',';
                result += dump_json(item);
            }
            return '[' + result + ']';
        }
        std::map<std::string_view, const Json *> fields;
        for (const auto &[key, value] : json.object()) fields.emplace(key, &value);
        for (const auto &[key, value] : fields) append_json_field(result, key, dump_json(*value));
        return '{' + result + '}';
    }

    bool valid_tool_name(std::string_view name) {
        return !name.empty() && name.size() <= 64 && std::all_of(name.begin(), name.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '_' || c == '-';
        });
    }

    struct ToolDefinitions {
        using Parameters = std::unordered_map<std::string, bool>;
        std::unordered_map<std::string, Parameters> functions;
        std::string description;
    };

    ToolDefinitions describe_tools(const Json &definitions) {
        ToolDefinitions result;
        std::string system = "# Tools\n\nYou are provided with function signatures within <tools></tools> XML tags:\n<tools>";
        auto &tools = definitions.array();
        check(!tools.empty() && tools.size() <= 64, "tools must contain 1 to 64 function definitions");
        for (const auto &tool : tools) {
            check(tool.at("type").string() == "function", "Only function tools are supported");
            const auto &function = tool.at("function");
            const auto &name = function.at("name").string();
            check(valid_tool_name(name), "Invalid tool name");
            ToolDefinitions::Parameters spec;
            if (const auto *parameters = function.find("parameters")) {
                if (const auto *type = parameters->find("type"))
                    check(type->string() == "object", "Tool parameters must describe an object");
                if (const auto *properties = parameters->find("properties"))
                    for (const auto &[key, schema] : properties->object()) spec.emplace(key, false);
                if (const auto *required = parameters->find("required"))
                    for (const auto &key : required->array()) {
                        auto parameter = spec.find(key.string());
                        check(parameter != spec.end(), "Required tool parameter is undeclared");
                        parameter->second = true;
                    }
            }
            check(result.functions.emplace(name, std::move(spec)).second, "Duplicate tool name");
            system += '\n';
            for (char c : dump_json(tool))
                if (c == '<') system += "\\u003c";
                else system += c;
        }
        system += "\n</tools>\n\nTool usage guidelines:\n"
                  "- You may call zero or more functions. If no function calls are needed, just answer normally and do not include any <function ... </function>.\n"
                  "- When calling a function, return an XML object within <function ... </function> using:\n"
                  "<function name=\"function-name\"><param name=\"param-name\">param-value</param></function>\n"
                  "- param-value may be multi-line. If it contains <, & or newline characters, wrap it in a CDATA block: "
                  "<param name=\"param-name\"><![CDATA[...multi-line value...]]></param>";
        result.description = std::move(system);
        return result;
    }

    struct ToolCall {
        std::string name;
        std::map<std::string, std::string> arguments;
    };

    std::string parse_xml_parameter(std::string_view &text) {
        const std::array entities{"&amp;"sv, "&lt;"sv, "&gt;"sv, "&quot;"sv, "&apos;"sv};
        constexpr std::string_view decoded = "&<>\"'";
        std::string value;
        while (!text.starts_with("</param>")) {
            size_t plain = text.find_first_of("<&");
            check(plain != std::string_view::npos, "Unclosed tool parameter");
            if (plain) {
                value += text.substr(0, plain);
                text.remove_prefix(plain);
            } else if (text.starts_with("<![CDATA[")) {
                size_t end = text.find("]]>", 9);
                check(end != std::string_view::npos, "Unclosed CDATA in tool parameter");
                value += text.substr(9, end - 9);
                text.remove_prefix(end + 3);
            } else if (text.front() == '&') {
                auto entity = std::find_if(entities.begin(), entities.end(), [&](auto name) { return text.starts_with(name); });
                check(entity != entities.end(), "Unsupported XML entity in tool parameter");
                value += decoded[entity - entities.begin()];
                text.remove_prefix(entity->size());
            } else {
                fail("Unexpected XML in tool parameter");
            }
        }
        text.remove_prefix("</param>"sv.size());
        return value;
    }

    std::vector<ToolCall> parse_tool_calls(std::string_view text, const ToolDefinitions &tools) {
        std::vector<ToolCall> calls;
        auto start = text.find("<function");
        if (start == std::string_view::npos) return calls;
        text.remove_prefix(start);
        auto expect = [&](std::string_view prefix) {
            check(text.starts_with(prefix), "Malformed MiniCPM5 tool call");
            text.remove_prefix(prefix.size());
        };
        auto name = [&](std::string_view tag) {
            expect(tag);
            text = trim_ascii_space(text);
            expect("name=");
            check(!text.empty() && (text.front() == '"' || text.front() == '\''), "Missing XML name quote");
            char quote = text.front();
            text.remove_prefix(1);
            size_t end = text.find(quote);
            check(end != std::string_view::npos, "Unclosed XML name");
            auto result = std::string(text.substr(0, end));
            text.remove_prefix(end + 1);
            text = trim_ascii_space(text);
            expect(">");
            return result;
        };
        while (!text.empty()) {
            ToolCall call{name("<function"), {}};
            auto tool = tools.functions.find(call.name);
            check(tool != tools.functions.end(), "Model requested an undeclared tool: " + call.name);
            text = trim_ascii_space(text);
            while (text.starts_with("<param")) {
                auto key = name("<param");
                check(tool->second.contains(key), "Model sent an undeclared tool parameter: " + key);
                auto value = parse_xml_parameter(text);
                check(call.arguments.emplace(std::move(key), std::move(value)).second, "Duplicate tool parameter");
                text = trim_ascii_space(text);
            }
            expect("</function>");
            for (const auto &[key, required] : tool->second)
                if (required) check(call.arguments.contains(key), "Model omitted required tool parameter: " + key);
            calls.push_back(std::move(call));
            text = trim_ascii_space(text);
        }
        return calls;
    }

    std::string encode_tool_results(const Json &results, const std::vector<std::string> &pending) {
        std::unordered_map<std::string, std::string> ordered;
        for (const auto &entry : results.array()) {
            const auto &id = entry.at("call_id").string();
            check(std::find(pending.begin(), pending.end(), id) != pending.end(), "Unknown tool call ID: " + id);
            const auto &content = entry.at("content");
            check(ordered.emplace(id, std::holds_alternative<std::string>(content.value) ?
                                      content.string() : dump_json(content)).second, "Duplicate tool result ID: " + id);
        }
        check(ordered.size() == pending.size(), "Send one result for each pending tool call");
        std::string response;
        for (const auto &id : pending) {
            response += "\n<tool_response>\n";
            for (char c : ordered.at(id)) {
                if (c == '<') response += "&lt;";
                else if (c == '&') response += "&amp;";
                else response += c;
            }
            response += "\n</tool_response>";
        }
        return response;
    }

    void serve_stdio(std::istream &input, std::ostream &output, LLMEngine &engine,
                     const ChatTemplate &chat_template, const Options &opts, const Json &config,
                     HybridText *model) {
        struct Job {
            std::string id = "null", session, prompt, image_path;
            size_t limit = 0;
            Request request;
            std::optional<ToolDefinitions> tools;
            std::optional<Json> results;
            Tokens tool_turn;
            std::optional<std::string> instruction;
            Tokens system;
            std::string stream_tail;
            bool tool_mode = false, saw_xml = false, thinking = false, reasoning = false;
        };
        struct ToolSession {
            ToolDefinitions definitions;
            Tokens exchange;
            std::vector<std::string> pending;
        };
        struct Session {
            Chat chat;
            std::optional<ToolSession> tools;
            std::optional<std::string> instruction;
            Tokens system;
            Session(const ChatTemplate &chat_template, LLMEngine &engine, uint32_t seed, bool cache)
                : chat(chat_template, engine, seed, cache) {}
        };
        std::mutex mutex;
        std::condition_variable available;
        std::deque<std::string> lines;
        bool eof = false;
        auto *tie = input.tie(nullptr);
        std::thread worker([&] {
            std::unordered_map<std::string, Session> sessions;
            size_t next_call_id = 0;
            std::list<Job> pending, active;
            // Splicing a pending job into active preserves its iterator and ID.
            std::unordered_map<std::string_view, std::list<Job>::iterator> jobs;
            auto erase_job = [&](auto it) {
                jobs.erase(it->id);
                (it->request ? active : pending).erase(it);
            };
            auto emit = [&](std::string_view id, std::string_view event, std::string_view field = {}, std::string_view value = {}, std::string_view object = {}) {
                output << "{\"id\":" << id << ",\"event\":" << quote_json(event);
                if (!field.empty()) output << ',' << quote_json(field) << ':' << quote_json(value);
                output << object << "}\n";
            };
            auto flush = [&] {
                output.flush();
                check(static_cast<bool>(output), "Cannot write stdio response");
            };
            auto send = [&](std::string_view id, std::string_view event, std::string_view key = {}, std::string_view value = {}, std::string_view fields = {}) {
                emit(id, event, key, value, fields);
                flush();
            };
            auto done = [&](const Job &job, std::string_view reason) {
                const auto *r = job.request.get();
                emit(job.id, "done", "finish_reason", reason,
                     ",\"prompt_tokens\":" + std::to_string(r ? r->prompt_size : 0) +
                     ",\"completion_tokens\":" + std::to_string(r ? r->completion_tokens : 0));
            };
            auto parse = [&](const std::string &line) {
                Job job;
                try {
                    auto request = JsonParser(line).parse();
                    auto request_id = [](const Json &id) -> std::string {
                        if (const auto *s = std::get_if<std::string>(&id.value)) return quote_json(*s);
                        if (const auto *n = std::get_if<Number>(&id.value)) return n->text;
                        fail("id must be a string or number");
                    };
                    job.id = request_id(request.at("id"));
                    check(!jobs.contains(job.id), "Duplicate request id");
                    if (const auto *session = request.find("session_id")) {
                        job.session = session->string();
                        check(!job.session.empty(), "session_id must not be empty");
                    }
                    const auto &method = request.at("method").string();
                    job.thinking = opts.thinking;
                    if (const auto *flag = request.find("enable_thinking")) {
                        check((method == "generate" || method == "tool_result") && std::holds_alternative<bool>(flag->value),
                              "enable_thinking requires a boolean on generate or tool_result");
                        job.thinking = flag->boolean();
                        check(!job.thinking || chat_template.supports_thinking(), "OLMoE does not support thinking mode");
                    }
                    if (const auto *system = request.find("system_prompt")) {
                        check(method == "generate", "system_prompt requires generate");
                        job.instruction = system->string();
                    }
                    if (method == "cancel") {
                        auto found = jobs.find(request_id(request.at("target_id")));
                        bool cancelled = found != jobs.end() && found->second->limit;
                        if (cancelled) {
                            auto target = found->second;
                            if (target->request) {
                                engine.cancel(target->request);
                                if (!target->image_path.empty() && !target->session.empty())
                                    sessions.at(target->session).chat.reset();
                            }
                            done(*target, "cancelled");
                            erase_job(target);
                        }
                        send(job.id, "done", {}, {}, cancelled ? ",\"cancelled\":true" : ",\"cancelled\":false");
                        return;
                    }
                    if (const auto *image = request.find("image_path")) {
                        check(method == "generate", "image_path requires generate");
                        check(model, "image_path requires MiniCPM-V");
                        job.image_path = image->string();
                        check(!job.image_path.empty() && job.image_path.find('\0') == std::string::npos,
                              "Invalid image_path");
                    }
                    if (const auto *tools = request.find("tools")) {
                        check(method == "generate" && chat_template.supports_tools() && !job.session.empty(),
                              "tools requires MiniCPM5 generate with a session_id");
                        job.tools = describe_tools(*tools);
                    }
                    if (method == "reset") {
                        check(!job.session.empty(), "reset requires session_id");
                    } else {
                        check(method == "generate" || method == "tool_result", "Unknown method " + method);
                        if (method == "tool_result") {
                            check(chat_template.supports_tools() && !job.session.empty(),
                                  "tool_result requires MiniCPM5 and a session_id");
                            job.results = request.at("results");
                        } else {
                            job.prompt = request.at("prompt").string();
                        }
                        job.limit = opts.max_tokens;
                        if (const auto *value = request.find("max_tokens")) {
                            auto requested = value->integer();
                            check(requested > 0 && requested <= 1'000'000, "max_tokens must be in 1..1000000");
                            job.limit = static_cast<size_t>(requested);
                        }
                    }
                    pending.push_back(std::move(job));
                    jobs.emplace(pending.back().id, std::prev(pending.end()));
                } catch (const std::exception &error) {
                    send(job.id, "error", "message", error.what());
                }
            };
            try {
                output << "{\"event\":\"ready\",\"protocol\":1}\n" << std::flush;
                while (true) {
                    std::deque<std::string> incoming;
                    {
                        std::unique_lock lock(mutex);
                        if (active.empty() && pending.empty())
                            available.wait(lock, [&] { return eof || !lines.empty(); });
                        incoming.swap(lines);
                        if (eof && incoming.empty() && pending.empty() && active.empty()) break;
                    }
                    for (const auto &line : incoming) parse(line);
                    for (auto it = pending.begin(); it != pending.end() && active.size() < opts.batch_size;) {
                        auto current = it++;
                        auto &job = *current;
                        if (!job.session.empty() && std::any_of(active.begin(), active.end(), [&](const Job &running)
                            { return running.session == job.session; }))
                            continue;
                        if (!job.limit) {
                            sessions.erase(job.session);
                            send(job.id, "reset");
                            erase_job(current);
                            continue;
                        }
                        Session one_turn(chat_template, engine, opts.seed, false);
                        auto &session = job.session.empty() ? one_turn :
                            sessions.try_emplace(job.session, chat_template, engine, opts.seed,
                                                 model && opts.session_cache).first->second;
                        auto &chat = session.chat;
                        auto stream = [&](std::string_view delta) {
                            if (!job.tool_mode || job.reasoning) {
                                if (job.reasoning && delta == "</think>") job.reasoning = false;
                                send(job.id, "delta", "text", delta);
                                return;
                            }
                            if (job.saw_xml) return;
                            constexpr auto marker = "<function"sv;
                            job.stream_tail.append(delta);
                            size_t visible = job.stream_tail.find(marker);
                            job.saw_xml = visible != std::string::npos;
                            if (!job.saw_xml) {
                                visible = job.stream_tail.size();
                                auto tail = std::string_view(job.stream_tail);
                                size_t candidate = tail.rfind('<');
                                if (candidate != tail.npos && marker.starts_with(tail.substr(candidate)))
                                    visible = candidate;
                            }
                            if (visible) send(job.id, "delta", "text", std::string_view(job.stream_tail).substr(0, visible));
                            if (job.saw_xml) job.stream_tail.clear();
                            else job.stream_tail.erase(0, visible);
                        };
                        try {
                            if (job.instruction)
                                check(chat.is_empty() && !session.tools,
                                      "system_prompt requires a new session. Reset this session first.");
                            if (job.tools) {
                                const auto &instruction = job.instruction ? job.instruction : session.instruction;
                                job.system = chat_template.tool_system(instruction, job.tools->description);
                                std::string{}.swap(job.tools->description);
                            } else if (job.instruction) job.system = chat_template.system_message(*job.instruction);
                            const auto &system = job.instruction || job.tools ? job.system : session.system;
                            auto &tool_session = session.tools;
                            bool awaiting = tool_session && !tool_session->pending.empty();
                            check(job.results.has_value() == awaiting,
                                  awaiting ? "Submit tool_result before the next user message" : "No pending tool calls");
                            if (job.tools || tool_session) {
                                job.tool_mode = true;
                                job.tool_turn = job.results ?
                                    chat_template.tool_results(encode_tool_results(*job.results, tool_session->pending)) :
                                    chat_template.tool_user(job.prompt);
                                auto turn = job.tool_turn;
                                append_tokens(turn, chat_template.assistant_start(job.thinking));
                                auto exchange = tool_session ? std::span<const int>(tool_session->exchange) : std::span<const int>{};
                                job.request = chat.submit_turn(std::move(turn), job.limit, stream, system, exchange);
                            } else if (job.image_path.empty()) {
                                job.request = chat.submit_turn(chat_template.pending_turn(job.prompt, job.thinking), job.limit, stream, system);
                            } else {
                                check(chat.is_empty(), "An image must start a new session. Reset this session first.");
                                auto image = RgbImage::load(utf8_path(job.image_path));
                                auto features = model->encode_image(opts.model, config, std::move(image), opts.max_slices);
                                job.request = chat.submit_image(job.prompt, job.limit, stream, config, std::move(features), system, job.thinking);
                            }
                            check(static_cast<bool>(job.request), "Input exceeds the context budget. Shorten the message.");
                        } catch (const std::exception &error) {
                            send(job.id, "error", "message", error.what());
                            erase_job(current);
                            continue;
                        }
                        job.request->prefilled_think = job.thinking && chat_template.prefills_think();
                        job.reasoning = job.tool_mode && job.thinking;
                        job.request->decode_tool_xml = job.tool_mode;
                        active.splice(active.end(), pending, current);
                    }
                    if (!active.empty()) check(engine.step(), "Generation cannot make progress");
                    for (auto it = active.begin(); it != active.end();) {
                        auto current = it++;
                        auto &job = *current;
                        if (!job.request->done) continue;
                        std::string_view reason = finish_reason_name(job.request->reason);
                        if (job.tool_mode) {
                            auto &session = sessions.at(job.session);
                            auto &chat = session.chat;
                            std::vector<ToolCall> calls;
                            try {
                                calls = parse_tool_calls(job.request->final_answer(), job.tools ? *job.tools : session.tools->definitions);
                                check(calls.empty() || job.request->reason == FinishReason::eos, "Tool call generation reached the token limit");
                            } catch (const std::exception &error) {
                                send(job.id, "error", "message", error.what());
                                erase_job(current);
                                continue;
                            }
                            if (job.tools) session.tools.emplace().definitions = std::move(*job.tools);
                            auto &state = *session.tools;
                            if (!job.stream_tail.empty()) send(job.id, "delta", "text", job.stream_tail);
                            auto assistant = calls.empty() ? chat_template.assistant_message(job.request->final_answer()) : chat_template.tool_assistant(job.request->final_answer());
                            append_tokens(state.exchange, job.tool_turn);
                            append_tokens(state.exchange, assistant);
                            state.pending.clear();
                            chat.complete_exchange(calls.empty() ? std::exchange(state.exchange, {}) : Tokens{}, *job.request);
                            if (!calls.empty()) {
                                for (const auto &call : calls) {
                                    auto id = "call-" + std::to_string(++next_call_id);
                                    state.pending.push_back(id);
                                    std::string args;
                                    for (const auto &[key, value] : call.arguments)
                                        append_json_field(args, key, quote_json(value));
                                    send(job.id, "tool_call", "call_id", id, ",\"name\":" + quote_json(call.name) + ",\"arguments\":{" + args + '}');
                                }
                                reason = "tool_calls";
                            }
                        } else if (!job.session.empty()) {
                            sessions.at(job.session).chat.complete_reply(job.prompt, *job.request, !job.image_path.empty());
                        }
                        if ((job.instruction || job.tools) && !job.session.empty()) {
                            auto &session = sessions.at(job.session);
                            if (job.instruction && chat_template.supports_tools())
                                session.instruction = std::move(job.instruction);
                            session.system = std::move(job.system);
                        }
                        done(job, reason);
                        flush();
                        erase_job(current);
                    }
                }
            } catch (const std::exception &error) {
                for (const auto &job : active) emit(job.id, "error", "message", error.what());
                output.flush();
                std::cerr << "minlm: " << error.what() << std::endl;
                std::_Exit(EXIT_FAILURE);
            }
        });
        auto close_input = [&] {
            {
                std::lock_guard lock(mutex);
                eof = true;
            }
            available.notify_one();
            worker.join();
            input.tie(tie);
        };
        try {
            for (std::string line; std::getline(input, line);) {
                {
                    std::lock_guard lock(mutex);
                    lines.push_back(std::move(line));
                }
                available.notify_one();
            }
        } catch (...) {
            close_input();
            throw;
        }
        close_input();
        check(input.eof() && !input.bad(), "Cannot read stdio request");
    }
    template <class T>
    void write_tensor_data(std::ofstream &output, std::span<const T> data) {
        if constexpr (std::endian::native == std::endian::little || sizeof(T) == 1) {
            output.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size_bytes()));
        } else {
            for (T value : data) {
                auto bytes = std::bit_cast<std::array<char, sizeof(T)>>(value);
                std::reverse(bytes.begin(), bytes.end());
                output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            }
        }
    }
    struct ConversionTensor {
        std::string name;
        std::string dtype;
        size_t rows;
        size_t columns;
    };
    uint64_t convert_shard(const fs::path &input, const fs::path &output,
                           const std::vector<std::string> &names, std::string &weight_map) {
        SafeTensors source(input);
        std::vector<ConversionTensor> tensors;
        std::string header = "{\"__metadata__\":{\"minlm_quantization\":" + quote_json(int8_format) + "}";
        uint64_t offset = 0;
        auto add_entry = [&](const std::string &name, std::string_view dtype, size_t rows, size_t columns,
                             uint64_t bytes) {
            header += "," + quote_json(name) + ":{\"dtype\":" + quote_json(dtype) +
                      ",\"shape\":[" + std::to_string(rows);
            if (columns) header += "," + std::to_string(columns);
            header += "],\"data_offsets\":[" + std::to_string(offset) + "," + std::to_string(offset + bytes) + "]}";
            offset += bytes;
            if (!weight_map.empty()) weight_map += ',';
            weight_map += quote_json(name) + ":" + quote_json(output.filename().string());
        };
        for (const auto &name : names) {
            const auto &info = source.tensors().at(name);
            const auto &shape = info.at("shape").array();
            const auto &dtype = info.at("dtype").string();
            check((shape.size() == 1 || shape.size() == 2) && (dtype == "BF16" || dtype == "F32") && !name.ends_with(".minlm_scale"), "Unsupported source tensor " + name);
            auto rows = shape[0].integer();
            auto columns = shape.size() == 2 ? shape[1].integer() : 0;
            check(rows > 0 && rows <= 1'000'000 && columns <= 1'000'000 && (shape.size() == 1 || columns > 0), "Invalid dimensions for " + name);
            auto r = static_cast<size_t>(rows);
            auto c = static_cast<size_t>(columns);
            tensors.push_back({name, dtype, r, c});
            if (c) {
                add_entry(name, "I8", r, c, rows * columns);
                add_entry(scale_name(name), "F32", r, 0, rows * 4);
            } else {
                add_entry(name, dtype, r, 0, rows * (dtype == "BF16" ? 2 : 4));
            }
        }
        header += '}';
        while (header.size() % 8 != 0) header += ' ';
        std::ofstream file(output, std::ios::binary);
        file.exceptions(std::ios::failbit | std::ios::badbit);
        const std::array<uint64_t, 1> header_size{header.size()};
        write_tensor_data(file, std::span<const uint64_t>(header_size));
        file.write(header.data(), static_cast<std::streamsize>(header.size()));
        for (const auto &tensor : tensors) {
            auto weight = source.load_weight(tensor.name, tensor.rows, tensor.columns);
            if (!tensor.columns) {
                if (tensor.dtype == "BF16") write_tensor_data(file, std::span<const uint16_t>(weight.bf16));
                else write_tensor_data(file, std::span<const float>(weight.fp32));
                continue;
            }
            std::vector<int8_t> quantized(tensor.columns);
            Floats scales(tensor.rows);
            for (size_t row = 0; row < tensor.rows; ++row) {
                size_t base = row * tensor.columns;
                float maximum = 0;
                for (size_t col = 0; col < tensor.columns; ++col) {
                    float value = weight.at(base + col);
                    if (!std::isfinite(value)) fail("Non-finite weight in " + tensor.name);
                    maximum = std::max(maximum, std::abs(value));
                }
                float scale = maximum / 127.0f;
                scales[row] = scale;
                for (size_t col = 0; col < tensor.columns; ++col) {
                    float x = scale > 0 ? weight.at(base + col) / scale : 0;
                    quantized[col] = static_cast<int8_t>(std::clamp(x + std::copysign(0.5f, x), -127.0f, 127.0f));
                }
                write_tensor_data(file, std::span<const int8_t>(quantized));
            }
            write_tensor_data(file, std::span<const float>(scales));
        }
        file.close();
        return offset;
    }
    void quantize_model(const fs::path &input, const fs::path &output) {
        Config config(read_json(input / "config.json"));
        auto index_file = input / "model.safetensors.index.json";
        bool sharded = fs::exists(index_file);
        std::map<std::string, std::vector<std::string>> shards;
        if (sharded) {
            auto index = read_json(index_file);
            for (const auto &[name, entry] : index.at("weight_map").object())
                shards[checked_shard_name(entry.string())].push_back(name);
        } else {
            SafeTensors source(input / "model.safetensors");
            for (const auto &[name, tensor] : source.tensors())
                if (name != "__metadata__") shards["model.safetensors"].push_back(name);
        }
        check(!shards.empty(), "No tensors to convert");
        check(fs::create_directory(output), "Output directory already exists");
        try {
            for (const char *name : {"config.json", "tokenizer.json"})
                fs::copy_file(input / name, output / name);
            for (const char *name : {"tokenizer_config.json", "generation_config.json", "special_tokens_map.json",
                                     "README.md", "LICENSE", "LICENSE.txt", "NOTICE"})
                if (fs::exists(input / name)) fs::copy_file(input / name, output / name);
            std::string weight_map;
            uint64_t total = 0;
            for (auto &[shard, names] : shards) {
                std::sort(names.begin(), names.end());
                std::cerr << "Quantizing " << shard << '\n';
                total += convert_shard(input / shard, output / shard, names, weight_map);
            }
            if (sharded) {
                std::ofstream index(output / "model.safetensors.index.json", std::ios::binary);
                index.exceptions(std::ios::failbit | std::ios::badbit);
                index << "{\"metadata\":{\"total_size\":" << total
                      << "},\"weight_map\":{" << weight_map << "}}\n";
                index.close();
            }
        } catch (...) {
            std::error_code error;
            fs::remove_all(output, error);
            throw;
        }
    }
    int cli(int argc, char **argv) {
        if (argc > 1 && argv[1] == "quantize"sv) {
            check(argc == 6 && argv[4] == "--dtype"sv && argv[5] == "int8"sv, "Usage: minlm quantize INPUT_DIR OUTPUT_DIR --dtype int8");
            quantize_model(utf8_path(argv[2]), utf8_path(argv[3]));
            return 0;
        }
        if (argc == 1 || (argc == 2 &&
                         (argv[1] == "--help"sv || argv[1] == "-h"sv || argv[1] == "help"sv))) {
            std::cout << "Usage: minlm MODEL_DIR [--threads N] [--context N] [--max-tokens N]\n"
                         "                       [--temperature T] [--seed N] [--kv-mib N]\n"
                         "                       [--stdio | --batch FILE|-] [--batch-size N] [--batch-tokens N] [--stats]\n"
                         "                       [--no-session-cache] [--no-warmup] [--thinking | --no-thinking]\n"
                         "                       [--image FILE.ppm --prompt TEXT] [--max-slices N]\n"
                         "       minlm quantize INPUT_DIR OUTPUT_DIR --dtype int8\n"
                         "Chat commands: /reset and /quit. Batch input is one prompt per line.\n";
            return argc == 1 ? 1 : 0;
        }
        auto opts = parse_options(argc, argv);
        check(!opts.stdio || opts.batch_file.empty(), "--stdio cannot be combined with --batch");
        const auto model_config = read_json(opts.model / "config.json");
        Config config(model_config);
        check(!opts.thinking || config.architecture != Architecture::olmoe, "OLMoE does not support thinking mode");
        check(opts.image_file.empty() == !opts.prompt, "--image and --prompt must be supplied together");
        if (opts.prompt)
            check(config.architecture == Architecture::minicpmv && !opts.stdio && opts.batch_file.empty(),
                  "--image requires MiniCPM-V and standalone generation");
        check(opts.context <= config.context, "--context exceeds the model context limit");
        check(opts.batch_tokens >= opts.batch_size, "--batch-tokens must be at least --batch-size");
        size_t width = config.kv_heads * config.head_dim;
        size_t page_bytes = BlockManager::page_bytes(config.kv_layers, width);
        size_t minimum_pages = BlockManager::pages_for(opts.context);
        uint64_t pages = opts.kv_mib ? (uint64_t{opts.kv_mib} << 20) / page_bytes : minimum_pages;
        check(pages >= minimum_pages && pages <= std::numeric_limits<size_t>::max(),
              "--kv-mib must hold one sequence at the configured context limit");
        bool hybrid = config.architecture == Architecture::minicpmv;
        std::string_view model_name = hybrid ? "MiniCPM-V" : config.architecture == Architecture::olmoe ? "OLMoE" :
                                      config.architecture == Architecture::minicpm5 ? "MiniCPM5" : "Qwen";
        std::cerr << "Loading " << model_name << " weights and tokenizer...\n";
        Tokenizer tokenizer(opts.model / "tokenizer.json", config.vocab);
        std::unique_ptr<Decoder> model;
        auto backend = make_backend(opts.threads);
        if (hybrid) model = std::make_unique<HybridText>(config, opts.model, backend, opts.context);
        else model = std::make_unique<Transformer>(config, opts.model, backend, opts.context);
        BlockManager pool(config.kv_layers, width, static_cast<size_t>(pages), !hybrid);
        Sampler sampler(opts.sampling, tokenizer.known());
        ChatTemplate chat_template(tokenizer, config, opts.thinking);
        if (opts.warmup && !opts.prompt && opts.batch_file.empty()) {
            // Isolate KV and statistics. Ignore EOS to exercise the next decode step.
            BlockManager scratch(config.kv_layers, width, 1, false);
            LLMEngine warmup(scratch, *model, tokenizer, sampler, {}, BlockManager::page_tokens, 1, 8);
            warmup.generate({Tokens(8, 1)}, 2, 42);
        }
        LLMEngine engine(pool, *model, tokenizer, sampler, chat_template.stop_tokens(),
                         opts.context, opts.batch_size, opts.batch_tokens);
        auto *image_model = hybrid ? static_cast<HybridText *>(model.get()) : nullptr;
        if (opts.prompt) {
            auto image = RgbImage::load(utf8_path(opts.image_file));
            auto features = image_model->encode_image(opts.model, model_config, std::move(image), opts.max_slices);
            Chat chat(chat_template, engine, opts.seed);
            auto request = chat.submit_image(*opts.prompt, opts.max_tokens,
                [](std::string_view text) { std::cout << text << std::flush; }, model_config, std::move(features));
            check(static_cast<bool>(request), "Image prompt reaches the context limit");
            chat.wait(request);
            std::cout << '\n';
        } else if (opts.stdio)
            serve_stdio(std::cin, std::cout, engine, chat_template, opts, model_config, image_model);
        else if (opts.batch_file.empty()) {
            Chat chat(chat_template, engine, opts.seed);
            run_interactive_chat(std::cin, std::cout, chat, opts.max_tokens, model_name);
        } else {
            std::ifstream file;
            if (opts.batch_file != "-") file = open_file(utf8_path(opts.batch_file));
            generate_batch(file.is_open() ? file : std::cin, std::cout, engine, chat_template, opts);
        }
        if (opts.stats) {
            const auto &stats = engine.stats();
            std::cerr << "requests=" << stats.requests << " steps=" << stats.steps
                      << " peak_active=" << stats.peak_active << " evaluated_tokens=" << stats.evaluated
                      << " reused_tokens=" << stats.reused << " preemptions=" << stats.preemptions
                      << " prefill_chunks=" << stats.prefill_chunks
                      << " decode_batches=" << stats.decode_batches
                      << " max_prefill_chunk=" << stats.max_prefill_chunk
                      << " kv_pages=" << pages;
            if (image_model) {
                image_model->print_image_stats(std::cerr);
                std::cerr << " session_reused_tokens=" << stats.session_reused
                          << " session_cache_evictions=" << stats.session_evictions;
            }
            std::cerr << '\n';
        }
        return 0;
    }
    struct UnicodeRange {
        uint32_t first, last, value;
    };
    constexpr UnicodeRange categories[] = { {0x30, 0x39, 2}, {0x41, 0x5a, 1}, {0x61, 0x7a, 1}, {0xaa, 0xaa, 1}, {0xb2, 0xb3, 2}, {0xb5, 0xb5, 1}, {0xb9, 0xb9, 2}, {0xba, 0xba, 1}, {0xbc, 0xbe, 2}, {0xc0, 0xd6, 1}, {0xd8, 0xf6, 1}, {0xf8, 0x2c1, 1}, {0x2c6, 0x2d1, 1}, {0x2e0, 0x2e4, 1}, {0x2ec, 0x2ec, 1}, {0x2ee, 0x2ee, 1}, {0x370, 0x374, 1}, {0x376, 0x377, 1}, {0x37a, 0x37d, 1}, {0x37f, 0x37f, 1}, {0x386, 0x386, 1}, {0x388, 0x38a, 1}, {0x38c, 0x38c, 1}, {0x38e, 0x3a1, 1}, {0x3a3, 0x3f5, 1}, {0x3f7, 0x481, 1}, {0x48a, 0x52f, 1}, {0x531, 0x556, 1}, {0x559, 0x559, 1}, {0x560, 0x588, 1}, {0x5d0, 0x5ea, 1}, {0x5ef, 0x5f2, 1}, {0x620, 0x64a, 1}, {0x660, 0x669, 2}, {0x66e, 0x66f, 1}, {0x671, 0x6d3, 1}, {0x6d5, 0x6d5, 1}, {0x6e5, 0x6e6, 1}, {0x6ee, 0x6ef, 1}, {0x6f0, 0x6f9, 2}, {0x6fa, 0x6fc, 1}, {0x6ff, 0x6ff, 1}, {0x710, 0x710, 1}, {0x712, 0x72f, 1}, {0x74d, 0x7a5, 1}, {0x7b1, 0x7b1, 1}, {0x7c0, 0x7c9, 2}, {0x7ca, 0x7ea, 1}, {0x7f4, 0x7f5, 1}, {0x7fa, 0x7fa, 1}, {0x800, 0x815, 1}, {0x81a, 0x81a, 1}, {0x824, 0x824, 1}, {0x828, 0x828, 1}, {0x840, 0x858, 1}, {0x860, 0x86a, 1}, {0x870, 0x887, 1}, {0x889, 0x88f, 1}, {0x8a0, 0x8c9, 1}, {0x904, 0x939, 1}, {0x93d, 0x93d, 1}, {0x950, 0x950, 1}, {0x958, 0x961, 1}, {0x966, 0x96f, 2}, {0x971, 0x980, 1}, {0x985, 0x98c, 1}, {0x98f, 0x990, 1}, {0x993, 0x9a8, 1}, {0x9aa, 0x9b0, 1}, {0x9b2, 0x9b2, 1}, {0x9b6, 0x9b9, 1}, {0x9bd, 0x9bd, 1}, {0x9ce, 0x9ce, 1}, {0x9dc, 0x9dd, 1}, {0x9df, 0x9e1, 1}, {0x9e6, 0x9ef, 2}, {0x9f0, 0x9f1, 1}, {0x9f4, 0x9f9, 2}, {0x9fc, 0x9fc, 1}, {0xa05, 0xa0a, 1}, {0xa0f, 0xa10, 1}, {0xa13, 0xa28, 1}, {0xa2a, 0xa30, 1}, {0xa32, 0xa33, 1}, {0xa35, 0xa36, 1}, {0xa38, 0xa39, 1}, {0xa59, 0xa5c, 1}, {0xa5e, 0xa5e, 1}, {0xa66, 0xa6f, 2}, {0xa72, 0xa74, 1}, {0xa85, 0xa8d, 1}, {0xa8f, 0xa91, 1}, {0xa93, 0xaa8, 1}, {0xaaa, 0xab0, 1}, {0xab2, 0xab3, 1}, {0xab5, 0xab9, 1}, {0xabd, 0xabd, 1}, {0xad0, 0xad0, 1}, {0xae0, 0xae1, 1}, {0xae6, 0xaef, 2}, {0xaf9, 0xaf9, 1}, {0xb05, 0xb0c, 1}, {0xb0f, 0xb10, 1}, {0xb13, 0xb28, 1}, {0xb2a, 0xb30, 1}, {0xb32, 0xb33, 1}, {0xb35, 0xb39, 1}, {0xb3d, 0xb3d, 1}, {0xb5c, 0xb5d, 1}, {0xb5f, 0xb61, 1}, {0xb66, 0xb6f, 2}, {0xb71, 0xb71, 1}, {0xb72, 0xb77, 2}, {0xb83, 0xb83, 1}, {0xb85, 0xb8a, 1}, {0xb8e, 0xb90, 1}, {0xb92, 0xb95, 1}, {0xb99, 0xb9a, 1}, {0xb9c, 0xb9c, 1}, {0xb9e, 0xb9f, 1}, {0xba3, 0xba4, 1}, {0xba8, 0xbaa, 1}, {0xbae, 0xbb9, 1}, {0xbd0, 0xbd0, 1}, {0xbe6, 0xbf2, 2}, {0xc05, 0xc0c, 1}, {0xc0e, 0xc10, 1}, {0xc12, 0xc28, 1}, {0xc2a, 0xc39, 1}, {0xc3d, 0xc3d, 1}, {0xc58, 0xc5a, 1}, {0xc5c, 0xc5d, 1}, {0xc60, 0xc61, 1}, {0xc66, 0xc6f, 2}, {0xc78, 0xc7e, 2}, {0xc80, 0xc80, 1}, {0xc85, 0xc8c, 1}, {0xc8e, 0xc90, 1}, {0xc92, 0xca8, 1}, {0xcaa, 0xcb3, 1}, {0xcb5, 0xcb9, 1}, {0xcbd, 0xcbd, 1}, {0xcdc, 0xcde, 1}, {0xce0, 0xce1, 1}, {0xce6, 0xcef, 2}, {0xcf1, 0xcf2, 1}, {0xd04, 0xd0c, 1}, {0xd0e, 0xd10, 1}, {0xd12, 0xd3a, 1}, {0xd3d, 0xd3d, 1}, {0xd4e, 0xd4e, 1}, {0xd54, 0xd56, 1}, {0xd58, 0xd5e, 2}, {0xd5f, 0xd61, 1}, {0xd66, 0xd78, 2}, {0xd7a, 0xd7f, 1}, {0xd85, 0xd96, 1}, {0xd9a, 0xdb1, 1}, {0xdb3, 0xdbb, 1}, {0xdbd, 0xdbd, 1}, {0xdc0, 0xdc6, 1}, {0xde6, 0xdef, 2}, {0xe01, 0xe30, 1}, {0xe32, 0xe33, 1}, {0xe40, 0xe46, 1}, {0xe50, 0xe59, 2}, {0xe81, 0xe82, 1}, {0xe84, 0xe84, 1}, {0xe86, 0xe8a, 1}, {0xe8c, 0xea3, 1}, {0xea5, 0xea5, 1}, {0xea7, 0xeb0, 1}, {0xeb2, 0xeb3, 1}, {0xebd, 0xebd, 1}, {0xec0, 0xec4, 1}, {0xec6, 0xec6, 1}, {0xed0, 0xed9, 2}, {0xedc, 0xedf, 1}, {0xf00, 0xf00, 1}, {0xf20, 0xf33, 2}, {0xf40, 0xf47, 1}, {0xf49, 0xf6c, 1}, {0xf88, 0xf8c, 1}, {0x1000, 0x102a, 1}, {0x103f, 0x103f, 1}, {0x1040, 0x1049, 2}, {0x1050, 0x1055, 1}, {0x105a, 0x105d, 1}, {0x1061, 0x1061, 1}, {0x1065, 0x1066, 1}, {0x106e, 0x1070, 1}, {0x1075, 0x1081, 1}, {0x108e, 0x108e, 1}, {0x1090, 0x1099, 2}, {0x10a0, 0x10c5, 1}, {0x10c7, 0x10c7, 1}, {0x10cd, 0x10cd, 1}, {0x10d0, 0x10fa, 1}, {0x10fc, 0x1248, 1}, {0x124a, 0x124d, 1}, {0x1250, 0x1256, 1}, {0x1258, 0x1258, 1}, {0x125a, 0x125d, 1}, {0x1260, 0x1288, 1}, {0x128a, 0x128d, 1}, {0x1290, 0x12b0, 1}, {0x12b2, 0x12b5, 1}, {0x12b8, 0x12be, 1}, {0x12c0, 0x12c0, 1}, {0x12c2, 0x12c5, 1}, {0x12c8, 0x12d6, 1}, {0x12d8, 0x1310, 1}, {0x1312, 0x1315, 1}, {0x1318, 0x135a, 1}, {0x1369, 0x137c, 2}, {0x1380, 0x138f, 1}, {0x13a0, 0x13f5, 1}, {0x13f8, 0x13fd, 1}, {0x1401, 0x166c, 1}, {0x166f, 0x167f, 1}, {0x1681, 0x169a, 1}, {0x16a0, 0x16ea, 1}, {0x16ee, 0x16f0, 2}, {0x16f1, 0x16f8, 1}, {0x1700, 0x1711, 1}, {0x171f, 0x1731, 1}, {0x1740, 0x1751, 1}, {0x1760, 0x176c, 1}, {0x176e, 0x1770, 1}, {0x1780, 0x17b3, 1}, {0x17d7, 0x17d7, 1}, {0x17dc, 0x17dc, 1}, {0x17e0, 0x17e9, 2}, {0x17f0, 0x17f9, 2}, {0x1810, 0x1819, 2}, {0x1820, 0x1878, 1}, {0x1880, 0x1884, 1}, {0x1887, 0x18a8, 1}, {0x18aa, 0x18aa, 1}, {0x18b0, 0x18f5, 1}, {0x1900, 0x191e, 1}, {0x1946, 0x194f, 2}, {0x1950, 0x196d, 1}, {0x1970, 0x1974, 1}, {0x1980, 0x19ab, 1}, {0x19b0, 0x19c9, 1}, {0x19d0, 0x19da, 2}, {0x1a00, 0x1a16, 1}, {0x1a20, 0x1a54, 1}, {0x1a80, 0x1a89, 2}, {0x1a90, 0x1a99, 2}, {0x1aa7, 0x1aa7, 1}, {0x1b05, 0x1b33, 1}, {0x1b45, 0x1b4c, 1}, {0x1b50, 0x1b59, 2}, {0x1b83, 0x1ba0, 1}, {0x1bae, 0x1baf, 1}, {0x1bb0, 0x1bb9, 2}, {0x1bba, 0x1be5, 1}, {0x1c00, 0x1c23, 1}, {0x1c40, 0x1c49, 2}, {0x1c4d, 0x1c4f, 1}, {0x1c50, 0x1c59, 2}, {0x1c5a, 0x1c7d, 1}, {0x1c80, 0x1c8a, 1}, {0x1c90, 0x1cba, 1}, {0x1cbd, 0x1cbf, 1}, {0x1ce9, 0x1cec, 1}, {0x1cee, 0x1cf3, 1}, {0x1cf5, 0x1cf6, 1}, {0x1cfa, 0x1cfa, 1}, {0x1d00, 0x1dbf, 1}, {0x1e00, 0x1f15, 1}, {0x1f18, 0x1f1d, 1}, {0x1f20, 0x1f45, 1}, {0x1f48, 0x1f4d, 1}, {0x1f50, 0x1f57, 1}, {0x1f59, 0x1f59, 1}, {0x1f5b, 0x1f5b, 1}, {0x1f5d, 0x1f5d, 1}, {0x1f5f, 0x1f7d, 1}, {0x1f80, 0x1fb4, 1}, {0x1fb6, 0x1fbc, 1}, {0x1fbe, 0x1fbe, 1}, {0x1fc2, 0x1fc4, 1}, {0x1fc6, 0x1fcc, 1}, {0x1fd0, 0x1fd3, 1}, {0x1fd6, 0x1fdb, 1}, {0x1fe0, 0x1fec, 1}, {0x1ff2, 0x1ff4, 1}, {0x1ff6, 0x1ffc, 1}, {0x2070, 0x2070, 2}, {0x2071, 0x2071, 1}, {0x2074, 0x2079, 2}, {0x207f, 0x207f, 1}, {0x2080, 0x2089, 2}, {0x2090, 0x209c, 1}, {0x2102, 0x2102, 1}, {0x2107, 0x2107, 1}, {0x210a, 0x2113, 1}, {0x2115, 0x2115, 1}, {0x2119, 0x211d, 1}, {0x2124, 0x2124, 1}, {0x2126, 0x2126, 1}, {0x2128, 0x2128, 1}, {0x212a, 0x212d, 1}, {0x212f, 0x2139, 1}, {0x213c, 0x213f, 1}, {0x2145, 0x2149, 1}, {0x214e, 0x214e, 1}, {0x2150, 0x2182, 2}, {0x2183, 0x2184, 1}, {0x2185, 0x2189, 2}, {0x2460, 0x249b, 2}, {0x24ea, 0x24ff, 2}, {0x2776, 0x2793, 2}, {0x2c00, 0x2ce4, 1}, {0x2ceb, 0x2cee, 1}, {0x2cf2, 0x2cf3, 1}, {0x2cfd, 0x2cfd, 2}, {0x2d00, 0x2d25, 1}, {0x2d27, 0x2d27, 1}, {0x2d2d, 0x2d2d, 1}, {0x2d30, 0x2d67, 1}, {0x2d6f, 0x2d6f, 1}, {0x2d80, 0x2d96, 1}, {0x2da0, 0x2da6, 1}, {0x2da8, 0x2dae, 1}, {0x2db0, 0x2db6, 1}, {0x2db8, 0x2dbe, 1}, {0x2dc0, 0x2dc6, 1}, {0x2dc8, 0x2dce, 1}, {0x2dd0, 0x2dd6, 1}, {0x2dd8, 0x2dde, 1}, {0x2e2f, 0x2e2f, 1}, {0x3005, 0x3006, 1}, {0x3007, 0x3007, 2}, {0x3021, 0x3029, 2}, {0x3031, 0x3035, 1}, {0x3038, 0x303a, 2}, {0x303b, 0x303c, 1}, {0x3041, 0x3096, 1}, {0x309d, 0x309f, 1}, {0x30a1, 0x30fa, 1}, {0x30fc, 0x30ff, 1}, {0x3105, 0x312f, 1}, {0x3131, 0x318e, 1}, {0x3192, 0x3195, 2}, {0x31a0, 0x31bf, 1}, {0x31f0, 0x31ff, 1}, {0x3220, 0x3229, 2}, {0x3248, 0x324f, 2}, {0x3251, 0x325f, 2}, {0x3280, 0x3289, 2}, {0x32b1, 0x32bf, 2}, {0x3400, 0x4dbf, 1}, {0x4e00, 0xa48c, 1}, {0xa4d0, 0xa4fd, 1}, {0xa500, 0xa60c, 1}, {0xa610, 0xa61f, 1}, {0xa620, 0xa629, 2}, {0xa62a, 0xa62b, 1}, {0xa640, 0xa66e, 1}, {0xa67f, 0xa69d, 1}, {0xa6a0, 0xa6e5, 1}, {0xa6e6, 0xa6ef, 2}, {0xa717, 0xa71f, 1}, {0xa722, 0xa788, 1}, {0xa78b, 0xa7dc, 1}, {0xa7f1, 0xa801, 1}, {0xa803, 0xa805, 1}, {0xa807, 0xa80a, 1}, {0xa80c, 0xa822, 1}, {0xa830, 0xa835, 2}, {0xa840, 0xa873, 1}, {0xa882, 0xa8b3, 1}, {0xa8d0, 0xa8d9, 2}, {0xa8f2, 0xa8f7, 1}, {0xa8fb, 0xa8fb, 1}, {0xa8fd, 0xa8fe, 1}, {0xa900, 0xa909, 2}, {0xa90a, 0xa925, 1}, {0xa930, 0xa946, 1}, {0xa960, 0xa97c, 1}, {0xa984, 0xa9b2, 1}, {0xa9cf, 0xa9cf, 1}, {0xa9d0, 0xa9d9, 2}, {0xa9e0, 0xa9e4, 1}, {0xa9e6, 0xa9ef, 1}, {0xa9f0, 0xa9f9, 2}, {0xa9fa, 0xa9fe, 1}, {0xaa00, 0xaa28, 1}, {0xaa40, 0xaa42, 1}, {0xaa44, 0xaa4b, 1}, {0xaa50, 0xaa59, 2}, {0xaa60, 0xaa76, 1}, {0xaa7a, 0xaa7a, 1}, {0xaa7e, 0xaaaf, 1}, {0xaab1, 0xaab1, 1}, {0xaab5, 0xaab6, 1}, {0xaab9, 0xaabd, 1}, {0xaac0, 0xaac0, 1}, {0xaac2, 0xaac2, 1}, {0xaadb, 0xaadd, 1}, {0xaae0, 0xaaea, 1}, {0xaaf2, 0xaaf4, 1}, {0xab01, 0xab06, 1}, {0xab09, 0xab0e, 1}, {0xab11, 0xab16, 1}, {0xab20, 0xab26, 1}, {0xab28, 0xab2e, 1}, {0xab30, 0xab5a, 1}, {0xab5c, 0xab69, 1}, {0xab70, 0xabe2, 1}, {0xabf0, 0xabf9, 2}, {0xac00, 0xd7a3, 1}, {0xd7b0, 0xd7c6, 1}, {0xd7cb, 0xd7fb, 1}, {0xf900, 0xfa6d, 1}, {0xfa70, 0xfad9, 1}, {0xfb00, 0xfb06, 1}, {0xfb13, 0xfb17, 1}, {0xfb1d, 0xfb1d, 1}, {0xfb1f, 0xfb28, 1}, {0xfb2a, 0xfb36, 1}, {0xfb38, 0xfb3c, 1}, {0xfb3e, 0xfb3e, 1}, {0xfb40, 0xfb41, 1}, {0xfb43, 0xfb44, 1}, {0xfb46, 0xfbb1, 1}, {0xfbd3, 0xfd3d, 1}, {0xfd50, 0xfd8f, 1}, {0xfd92, 0xfdc7, 1}, {0xfdf0, 0xfdfb, 1}, {0xfe70, 0xfe74, 1}, {0xfe76, 0xfefc, 1}, {0xff10, 0xff19, 2}, {0xff21, 0xff3a, 1}, {0xff41, 0xff5a, 1}, {0xff66, 0xffbe, 1}, {0xffc2, 0xffc7, 1}, {0xffca, 0xffcf, 1}, {0xffd2, 0xffd7, 1}, {0xffda, 0xffdc, 1}, {0x10000, 0x1000b, 1}, {0x1000d, 0x10026, 1}, {0x10028, 0x1003a, 1}, {0x1003c, 0x1003d, 1}, {0x1003f, 0x1004d, 1}, {0x10050, 0x1005d, 1}, {0x10080, 0x100fa, 1}, {0x10107, 0x10133, 2}, {0x10140, 0x10178, 2}, {0x1018a, 0x1018b, 2}, {0x10280, 0x1029c, 1}, {0x102a0, 0x102d0, 1}, {0x102e1, 0x102fb, 2}, {0x10300, 0x1031f, 1}, {0x10320, 0x10323, 2}, {0x1032d, 0x10340, 1}, {0x10341, 0x10341, 2}, {0x10342, 0x10349, 1}, {0x1034a, 0x1034a, 2}, {0x10350, 0x10375, 1}, {0x10380, 0x1039d, 1}, {0x103a0, 0x103c3, 1}, {0x103c8, 0x103cf, 1}, {0x103d1, 0x103d5, 2}, {0x10400, 0x1049d, 1}, {0x104a0, 0x104a9, 2}, {0x104b0, 0x104d3, 1}, {0x104d8, 0x104fb, 1}, {0x10500, 0x10527, 1}, {0x10530, 0x10563, 1}, {0x10570, 0x1057a, 1}, {0x1057c, 0x1058a, 1}, {0x1058c, 0x10592, 1}, {0x10594, 0x10595, 1}, {0x10597, 0x105a1, 1}, {0x105a3, 0x105b1, 1}, {0x105b3, 0x105b9, 1}, {0x105bb, 0x105bc, 1}, {0x105c0, 0x105f3, 1}, {0x10600, 0x10736, 1}, {0x10740, 0x10755, 1}, {0x10760, 0x10767, 1}, {0x10780, 0x10785, 1}, {0x10787, 0x107b0, 1}, {0x107b2, 0x107ba, 1}, {0x10800, 0x10805, 1}, {0x10808, 0x10808, 1}, {0x1080a, 0x10835, 1}, {0x10837, 0x10838, 1}, {0x1083c, 0x1083c, 1}, {0x1083f, 0x10855, 1}, {0x10858, 0x1085f, 2}, {0x10860, 0x10876, 1}, {0x10879, 0x1087f, 2}, {0x10880, 0x1089e, 1}, {0x108a7, 0x108af, 2}, {0x108e0, 0x108f2, 1}, {0x108f4, 0x108f5, 1}, {0x108fb, 0x108ff, 2}, {0x10900, 0x10915, 1}, {0x10916, 0x1091b, 2}, {0x10920, 0x10939, 1}, {0x10940, 0x10959, 1}, {0x10980, 0x109b7, 1}, {0x109bc, 0x109bd, 2}, {0x109be, 0x109bf, 1}, {0x109c0, 0x109cf, 2}, {0x109d2, 0x109ff, 2}, {0x10a00, 0x10a00, 1}, {0x10a10, 0x10a13, 1}, {0x10a15, 0x10a17, 1}, {0x10a19, 0x10a35, 1}, {0x10a40, 0x10a48, 2}, {0x10a60, 0x10a7c, 1}, {0x10a7d, 0x10a7e, 2}, {0x10a80, 0x10a9c, 1}, {0x10a9d, 0x10a9f, 2}, {0x10ac0, 0x10ac7, 1}, {0x10ac9, 0x10ae4, 1}, {0x10aeb, 0x10aef, 2}, {0x10b00, 0x10b35, 1}, {0x10b40, 0x10b55, 1}, {0x10b58, 0x10b5f, 2}, {0x10b60, 0x10b72, 1}, {0x10b78, 0x10b7f, 2}, {0x10b80, 0x10b91, 1}, {0x10ba9, 0x10baf, 2}, {0x10c00, 0x10c48, 1}, {0x10c80, 0x10cb2, 1}, {0x10cc0, 0x10cf2, 1}, {0x10cfa, 0x10cff, 2}, {0x10d00, 0x10d23, 1}, {0x10d30, 0x10d39, 2}, {0x10d40, 0x10d49, 2}, {0x10d4a, 0x10d65, 1}, {0x10d6f, 0x10d85, 1}, {0x10e60, 0x10e7e, 2}, {0x10e80, 0x10ea9, 1}, {0x10eb0, 0x10eb1, 1}, {0x10ec2, 0x10ec7, 1}, {0x10f00, 0x10f1c, 1}, {0x10f1d, 0x10f26, 2}, {0x10f27, 0x10f27, 1}, {0x10f30, 0x10f45, 1}, {0x10f51, 0x10f54, 2}, {0x10f70, 0x10f81, 1}, {0x10fb0, 0x10fc4, 1}, {0x10fc5, 0x10fcb, 2}, {0x10fe0, 0x10ff6, 1}, {0x11003, 0x11037, 1}, {0x11052, 0x1106f, 2}, {0x11071, 0x11072, 1}, {0x11075, 0x11075, 1}, {0x11083, 0x110af, 1}, {0x110d0, 0x110e8, 1}, {0x110f0, 0x110f9, 2}, {0x11103, 0x11126, 1}, {0x11136, 0x1113f, 2}, {0x11144, 0x11144, 1}, {0x11147, 0x11147, 1}, {0x11150, 0x11172, 1}, {0x11176, 0x11176, 1}, {0x11183, 0x111b2, 1}, {0x111c1, 0x111c4, 1}, {0x111d0, 0x111d9, 2}, {0x111da, 0x111da, 1}, {0x111dc, 0x111dc, 1}, {0x111e1, 0x111f4, 2}, {0x11200, 0x11211, 1}, {0x11213, 0x1122b, 1}, {0x1123f, 0x11240, 1}, {0x11280, 0x11286, 1}, {0x11288, 0x11288, 1}, {0x1128a, 0x1128d, 1}, {0x1128f, 0x1129d, 1}, {0x1129f, 0x112a8, 1}, {0x112b0, 0x112de, 1}, {0x112f0, 0x112f9, 2}, {0x11305, 0x1130c, 1}, {0x1130f, 0x11310, 1}, {0x11313, 0x11328, 1}, {0x1132a, 0x11330, 1}, {0x11332, 0x11333, 1}, {0x11335, 0x11339, 1}, {0x1133d, 0x1133d, 1}, {0x11350, 0x11350, 1}, {0x1135d, 0x11361, 1}, {0x11380, 0x11389, 1}, {0x1138b, 0x1138b, 1}, {0x1138e, 0x1138e, 1}, {0x11390, 0x113b5, 1}, {0x113b7, 0x113b7, 1}, {0x113d1, 0x113d1, 1}, {0x113d3, 0x113d3, 1}, {0x11400, 0x11434, 1}, {0x11447, 0x1144a, 1}, {0x11450, 0x11459, 2}, {0x1145f, 0x11461, 1}, {0x11480, 0x114af, 1}, {0x114c4, 0x114c5, 1}, {0x114c7, 0x114c7, 1}, {0x114d0, 0x114d9, 2}, {0x11580, 0x115ae, 1}, {0x115d8, 0x115db, 1}, {0x11600, 0x1162f, 1}, {0x11644, 0x11644, 1}, {0x11650, 0x11659, 2}, {0x11680, 0x116aa, 1}, {0x116b8, 0x116b8, 1}, {0x116c0, 0x116c9, 2}, {0x116d0, 0x116e3, 2}, {0x11700, 0x1171a, 1}, {0x11730, 0x1173b, 2}, {0x11740, 0x11746, 1}, {0x11800, 0x1182b, 1}, {0x118a0, 0x118df, 1}, {0x118e0, 0x118f2, 2}, {0x118ff, 0x11906, 1}, {0x11909, 0x11909, 1}, {0x1190c, 0x11913, 1}, {0x11915, 0x11916, 1}, {0x11918, 0x1192f, 1}, {0x1193f, 0x1193f, 1}, {0x11941, 0x11941, 1}, {0x11950, 0x11959, 2}, {0x119a0, 0x119a7, 1}, {0x119aa, 0x119d0, 1}, {0x119e1, 0x119e1, 1}, {0x119e3, 0x119e3, 1}, {0x11a00, 0x11a00, 1}, {0x11a0b, 0x11a32, 1}, {0x11a3a, 0x11a3a, 1}, {0x11a50, 0x11a50, 1}, {0x11a5c, 0x11a89, 1}, {0x11a9d, 0x11a9d, 1}, {0x11ab0, 0x11af8, 1}, {0x11bc0, 0x11be0, 1}, {0x11bf0, 0x11bf9, 2}, {0x11c00, 0x11c08, 1}, {0x11c0a, 0x11c2e, 1}, {0x11c40, 0x11c40, 1}, {0x11c50, 0x11c6c, 2}, {0x11c72, 0x11c8f, 1}, {0x11d00, 0x11d06, 1}, {0x11d08, 0x11d09, 1}, {0x11d0b, 0x11d30, 1}, {0x11d46, 0x11d46, 1}, {0x11d50, 0x11d59, 2}, {0x11d60, 0x11d65, 1}, {0x11d67, 0x11d68, 1}, {0x11d6a, 0x11d89, 1}, {0x11d98, 0x11d98, 1}, {0x11da0, 0x11da9, 2}, {0x11db0, 0x11ddb, 1}, {0x11de0, 0x11de9, 2}, {0x11ee0, 0x11ef2, 1}, {0x11f02, 0x11f02, 1}, {0x11f04, 0x11f10, 1}, {0x11f12, 0x11f33, 1}, {0x11f50, 0x11f59, 2}, {0x11fb0, 0x11fb0, 1}, {0x11fc0, 0x11fd4, 2}, {0x12000, 0x12399, 1}, {0x12400, 0x1246e, 2}, {0x12480, 0x12543, 1}, {0x12f90, 0x12ff0, 1}, {0x13000, 0x1342f, 1}, {0x13441, 0x13446, 1}, {0x13460, 0x143fa, 1}, {0x14400, 0x14646, 1}, {0x16100, 0x1611d, 1}, {0x16130, 0x16139, 2}, {0x16800, 0x16a38, 1}, {0x16a40, 0x16a5e, 1}, {0x16a60, 0x16a69, 2}, {0x16a70, 0x16abe, 1}, {0x16ac0, 0x16ac9, 2}, {0x16ad0, 0x16aed, 1}, {0x16b00, 0x16b2f, 1}, {0x16b40, 0x16b43, 1}, {0x16b50, 0x16b59, 2}, {0x16b5b, 0x16b61, 2}, {0x16b63, 0x16b77, 1}, {0x16b7d, 0x16b8f, 1}, {0x16d40, 0x16d6c, 1}, {0x16d70, 0x16d79, 2}, {0x16e40, 0x16e7f, 1}, {0x16e80, 0x16e96, 2}, {0x16ea0, 0x16eb8, 1}, {0x16ebb, 0x16ed3, 1}, {0x16f00, 0x16f4a, 1}, {0x16f50, 0x16f50, 1}, {0x16f93, 0x16f9f, 1}, {0x16fe0, 0x16fe1, 1}, {0x16fe3, 0x16fe3, 1}, {0x16ff2, 0x16ff3, 1}, {0x16ff4, 0x16ff6, 2}, {0x17000, 0x18cd5, 1}, {0x18cff, 0x18d1e, 1}, {0x18d80, 0x18df2, 1}, {0x1aff0, 0x1aff3, 1}, {0x1aff5, 0x1affb, 1}, {0x1affd, 0x1affe, 1}, {0x1b000, 0x1b122, 1}, {0x1b132, 0x1b132, 1}, {0x1b150, 0x1b152, 1}, {0x1b155, 0x1b155, 1}, {0x1b164, 0x1b167, 1}, {0x1b170, 0x1b2fb, 1}, {0x1bc00, 0x1bc6a, 1}, {0x1bc70, 0x1bc7c, 1}, {0x1bc80, 0x1bc88, 1}, {0x1bc90, 0x1bc99, 1}, {0x1ccf0, 0x1ccf9, 2}, {0x1d2c0, 0x1d2d3, 2}, {0x1d2e0, 0x1d2f3, 2}, {0x1d360, 0x1d378, 2}, {0x1d400, 0x1d454, 1}, {0x1d456, 0x1d49c, 1}, {0x1d49e, 0x1d49f, 1}, {0x1d4a2, 0x1d4a2, 1}, {0x1d4a5, 0x1d4a6, 1}, {0x1d4a9, 0x1d4ac, 1}, {0x1d4ae, 0x1d4b9, 1}, {0x1d4bb, 0x1d4bb, 1}, {0x1d4bd, 0x1d4c3, 1}, {0x1d4c5, 0x1d505, 1}, {0x1d507, 0x1d50a, 1}, {0x1d50d, 0x1d514, 1}, {0x1d516, 0x1d51c, 1}, {0x1d51e, 0x1d539, 1}, {0x1d53b, 0x1d53e, 1}, {0x1d540, 0x1d544, 1}, {0x1d546, 0x1d546, 1}, {0x1d54a, 0x1d550, 1}, {0x1d552, 0x1d6a5, 1}, {0x1d6a8, 0x1d6c0, 1}, {0x1d6c2, 0x1d6da, 1}, {0x1d6dc, 0x1d6fa, 1}, {0x1d6fc, 0x1d714, 1}, {0x1d716, 0x1d734, 1}, {0x1d736, 0x1d74e, 1}, {0x1d750, 0x1d76e, 1}, {0x1d770, 0x1d788, 1}, {0x1d78a, 0x1d7a8, 1}, {0x1d7aa, 0x1d7c2, 1}, {0x1d7c4, 0x1d7cb, 1}, {0x1d7ce, 0x1d7ff, 2}, {0x1df00, 0x1df1e, 1}, {0x1df25, 0x1df2a, 1}, {0x1e030, 0x1e06d, 1}, {0x1e100, 0x1e12c, 1}, {0x1e137, 0x1e13d, 1}, {0x1e140, 0x1e149, 2}, {0x1e14e, 0x1e14e, 1}, {0x1e290, 0x1e2ad, 1}, {0x1e2c0, 0x1e2eb, 1}, {0x1e2f0, 0x1e2f9, 2}, {0x1e4d0, 0x1e4eb, 1}, {0x1e4f0, 0x1e4f9, 2}, {0x1e5d0, 0x1e5ed, 1}, {0x1e5f0, 0x1e5f0, 1}, {0x1e5f1, 0x1e5fa, 2}, {0x1e6c0, 0x1e6de, 1}, {0x1e6e0, 0x1e6e2, 1}, {0x1e6e4, 0x1e6e5, 1}, {0x1e6e7, 0x1e6ed, 1}, {0x1e6f0, 0x1e6f4, 1}, {0x1e6fe, 0x1e6ff, 1}, {0x1e7e0, 0x1e7e6, 1}, {0x1e7e8, 0x1e7eb, 1}, {0x1e7ed, 0x1e7ee, 1}, {0x1e7f0, 0x1e7fe, 1}, {0x1e800, 0x1e8c4, 1}, {0x1e8c7, 0x1e8cf, 2}, {0x1e900, 0x1e943, 1}, {0x1e94b, 0x1e94b, 1}, {0x1e950, 0x1e959, 2}, {0x1ec71, 0x1ecab, 2}, {0x1ecad, 0x1ecaf, 2}, {0x1ecb1, 0x1ecb4, 2}, {0x1ed01, 0x1ed2d, 2}, {0x1ed2f, 0x1ed3d, 2}, {0x1ee00, 0x1ee03, 1}, {0x1ee05, 0x1ee1f, 1}, {0x1ee21, 0x1ee22, 1}, {0x1ee24, 0x1ee24, 1}, {0x1ee27, 0x1ee27, 1}, {0x1ee29, 0x1ee32, 1}, {0x1ee34, 0x1ee37, 1}, {0x1ee39, 0x1ee39, 1}, {0x1ee3b, 0x1ee3b, 1}, {0x1ee42, 0x1ee42, 1}, {0x1ee47, 0x1ee47, 1}, {0x1ee49, 0x1ee49, 1}, {0x1ee4b, 0x1ee4b, 1}, {0x1ee4d, 0x1ee4f, 1}, {0x1ee51, 0x1ee52, 1}, {0x1ee54, 0x1ee54, 1}, {0x1ee57, 0x1ee57, 1}, {0x1ee59, 0x1ee59, 1}, {0x1ee5b, 0x1ee5b, 1}, {0x1ee5d, 0x1ee5d, 1}, {0x1ee5f, 0x1ee5f, 1}, {0x1ee61, 0x1ee62, 1}, {0x1ee64, 0x1ee64, 1}, {0x1ee67, 0x1ee6a, 1}, {0x1ee6c, 0x1ee72, 1}, {0x1ee74, 0x1ee77, 1}, {0x1ee79, 0x1ee7c, 1}, {0x1ee7e, 0x1ee7e, 1}, {0x1ee80, 0x1ee89, 1}, {0x1ee8b, 0x1ee9b, 1}, {0x1eea1, 0x1eea3, 1}, {0x1eea5, 0x1eea9, 1}, {0x1eeab, 0x1eebb, 1}, {0x1f100, 0x1f10c, 2}, {0x1fbf0, 0x1fbf9, 2}, {0x20000, 0x2a6df, 1}, {0x2a700, 0x2b81d, 1}, {0x2b820, 0x2cead, 1}, {0x2ceb0, 0x2ebe0, 1}, {0x2ebf0, 0x2ee5d, 1}, {0x2f800, 0x2fa1d, 1}, {0x30000, 0x3134a, 1}, {0x31350, 0x33479, 1}, };
    constexpr UnicodeRange combining_classes[] = { {0x300, 0x314, 230}, {0x315, 0x315, 232}, {0x316, 0x319, 220}, {0x31a, 0x31a, 232}, {0x31b, 0x31b, 216}, {0x31c, 0x320, 220}, {0x321, 0x322, 202}, {0x323, 0x326, 220}, {0x327, 0x328, 202}, {0x329, 0x333, 220}, {0x334, 0x338, 1}, {0x339, 0x33c, 220}, {0x33d, 0x344, 230}, {0x345, 0x345, 240}, {0x346, 0x346, 230}, {0x347, 0x349, 220}, {0x34a, 0x34c, 230}, {0x34d, 0x34e, 220}, {0x350, 0x352, 230}, {0x353, 0x356, 220}, {0x357, 0x357, 230}, {0x358, 0x358, 232}, {0x359, 0x35a, 220}, {0x35b, 0x35b, 230}, {0x35c, 0x35c, 233}, {0x35d, 0x35e, 234}, {0x35f, 0x35f, 233}, {0x360, 0x361, 234}, {0x362, 0x362, 233}, {0x363, 0x36f, 230}, {0x483, 0x487, 230}, {0x591, 0x591, 220}, {0x592, 0x595, 230}, {0x596, 0x596, 220}, {0x597, 0x599, 230}, {0x59a, 0x59a, 222}, {0x59b, 0x59b, 220}, {0x59c, 0x5a1, 230}, {0x5a2, 0x5a7, 220}, {0x5a8, 0x5a9, 230}, {0x5aa, 0x5aa, 220}, {0x5ab, 0x5ac, 230}, {0x5ad, 0x5ad, 222}, {0x5ae, 0x5ae, 228}, {0x5af, 0x5af, 230}, {0x5b0, 0x5b0, 10}, {0x5b1, 0x5b1, 11}, {0x5b2, 0x5b2, 12}, {0x5b3, 0x5b3, 13}, {0x5b4, 0x5b4, 14}, {0x5b5, 0x5b5, 15}, {0x5b6, 0x5b6, 16}, {0x5b7, 0x5b7, 17}, {0x5b8, 0x5b8, 18}, {0x5b9, 0x5ba, 19}, {0x5bb, 0x5bb, 20}, {0x5bc, 0x5bc, 21}, {0x5bd, 0x5bd, 22}, {0x5bf, 0x5bf, 23}, {0x5c1, 0x5c1, 24}, {0x5c2, 0x5c2, 25}, {0x5c4, 0x5c4, 230}, {0x5c5, 0x5c5, 220}, {0x5c7, 0x5c7, 18}, {0x610, 0x617, 230}, {0x618, 0x618, 30}, {0x619, 0x619, 31}, {0x61a, 0x61a, 32}, {0x64b, 0x64b, 27}, {0x64c, 0x64c, 28}, {0x64d, 0x64d, 29}, {0x64e, 0x64e, 30}, {0x64f, 0x64f, 31}, {0x650, 0x650, 32}, {0x651, 0x651, 33}, {0x652, 0x652, 34}, {0x653, 0x654, 230}, {0x655, 0x656, 220}, {0x657, 0x65b, 230}, {0x65c, 0x65c, 220}, {0x65d, 0x65e, 230}, {0x65f, 0x65f, 220}, {0x670, 0x670, 35}, {0x6d6, 0x6dc, 230}, {0x6df, 0x6e2, 230}, {0x6e3, 0x6e3, 220}, {0x6e4, 0x6e4, 230}, {0x6e7, 0x6e8, 230}, {0x6ea, 0x6ea, 220}, {0x6eb, 0x6ec, 230}, {0x6ed, 0x6ed, 220}, {0x711, 0x711, 36}, {0x730, 0x730, 230}, {0x731, 0x731, 220}, {0x732, 0x733, 230}, {0x734, 0x734, 220}, {0x735, 0x736, 230}, {0x737, 0x739, 220}, {0x73a, 0x73a, 230}, {0x73b, 0x73c, 220}, {0x73d, 0x73d, 230}, {0x73e, 0x73e, 220}, {0x73f, 0x741, 230}, {0x742, 0x742, 220}, {0x743, 0x743, 230}, {0x744, 0x744, 220}, {0x745, 0x745, 230}, {0x746, 0x746, 220}, {0x747, 0x747, 230}, {0x748, 0x748, 220}, {0x749, 0x74a, 230}, {0x7eb, 0x7f1, 230}, {0x7f2, 0x7f2, 220}, {0x7f3, 0x7f3, 230}, {0x7fd, 0x7fd, 220}, {0x816, 0x819, 230}, {0x81b, 0x823, 230}, {0x825, 0x827, 230}, {0x829, 0x82d, 230}, {0x859, 0x85b, 220}, {0x897, 0x898, 230}, {0x899, 0x89b, 220}, {0x89c, 0x89f, 230}, {0x8ca, 0x8ce, 230}, {0x8cf, 0x8d3, 220}, {0x8d4, 0x8e1, 230}, {0x8e3, 0x8e3, 220}, {0x8e4, 0x8e5, 230}, {0x8e6, 0x8e6, 220}, {0x8e7, 0x8e8, 230}, {0x8e9, 0x8e9, 220}, {0x8ea, 0x8ec, 230}, {0x8ed, 0x8ef, 220}, {0x8f0, 0x8f0, 27}, {0x8f1, 0x8f1, 28}, {0x8f2, 0x8f2, 29}, {0x8f3, 0x8f5, 230}, {0x8f6, 0x8f6, 220}, {0x8f7, 0x8f8, 230}, {0x8f9, 0x8fa, 220}, {0x8fb, 0x8ff, 230}, {0x93c, 0x93c, 7}, {0x94d, 0x94d, 9}, {0x951, 0x951, 230}, {0x952, 0x952, 220}, {0x953, 0x954, 230}, {0x9bc, 0x9bc, 7}, {0x9cd, 0x9cd, 9}, {0x9fe, 0x9fe, 230}, {0xa3c, 0xa3c, 7}, {0xa4d, 0xa4d, 9}, {0xabc, 0xabc, 7}, {0xacd, 0xacd, 9}, {0xb3c, 0xb3c, 7}, {0xb4d, 0xb4d, 9}, {0xbcd, 0xbcd, 9}, {0xc3c, 0xc3c, 7}, {0xc4d, 0xc4d, 9}, {0xc55, 0xc55, 84}, {0xc56, 0xc56, 91}, {0xcbc, 0xcbc, 7}, {0xccd, 0xccd, 9}, {0xd3b, 0xd3c, 9}, {0xd4d, 0xd4d, 9}, {0xdca, 0xdca, 9}, {0xe38, 0xe39, 103}, {0xe3a, 0xe3a, 9}, {0xe48, 0xe4b, 107}, {0xeb8, 0xeb9, 118}, {0xeba, 0xeba, 9}, {0xec8, 0xecb, 122}, {0xf18, 0xf19, 220}, {0xf35, 0xf35, 220}, {0xf37, 0xf37, 220}, {0xf39, 0xf39, 216}, {0xf71, 0xf71, 129}, {0xf72, 0xf72, 130}, {0xf74, 0xf74, 132}, {0xf7a, 0xf7d, 130}, {0xf80, 0xf80, 130}, {0xf82, 0xf83, 230}, {0xf84, 0xf84, 9}, {0xf86, 0xf87, 230}, {0xfc6, 0xfc6, 220}, {0x1037, 0x1037, 7}, {0x1039, 0x103a, 9}, {0x108d, 0x108d, 220}, {0x135d, 0x135f, 230}, {0x1714, 0x1715, 9}, {0x1734, 0x1734, 9}, {0x17d2, 0x17d2, 9}, {0x17dd, 0x17dd, 230}, {0x18a9, 0x18a9, 228}, {0x1939, 0x1939, 222}, {0x193a, 0x193a, 230}, {0x193b, 0x193b, 220}, {0x1a17, 0x1a17, 230}, {0x1a18, 0x1a18, 220}, {0x1a60, 0x1a60, 9}, {0x1a75, 0x1a7c, 230}, {0x1a7f, 0x1a7f, 220}, {0x1ab0, 0x1ab4, 230}, {0x1ab5, 0x1aba, 220}, {0x1abb, 0x1abc, 230}, {0x1abd, 0x1abd, 220}, {0x1abf, 0x1ac0, 220}, {0x1ac1, 0x1ac2, 230}, {0x1ac3, 0x1ac4, 220}, {0x1ac5, 0x1ac9, 230}, {0x1aca, 0x1aca, 220}, {0x1acb, 0x1adc, 230}, {0x1add, 0x1add, 220}, {0x1ae0, 0x1ae5, 230}, {0x1ae6, 0x1ae6, 220}, {0x1ae7, 0x1aea, 230}, {0x1aeb, 0x1aeb, 234}, {0x1b34, 0x1b34, 7}, {0x1b44, 0x1b44, 9}, {0x1b6b, 0x1b6b, 230}, {0x1b6c, 0x1b6c, 220}, {0x1b6d, 0x1b73, 230}, {0x1baa, 0x1bab, 9}, {0x1be6, 0x1be6, 7}, {0x1bf2, 0x1bf3, 9}, {0x1c37, 0x1c37, 7}, {0x1cd0, 0x1cd2, 230}, {0x1cd4, 0x1cd4, 1}, {0x1cd5, 0x1cd9, 220}, {0x1cda, 0x1cdb, 230}, {0x1cdc, 0x1cdf, 220}, {0x1ce0, 0x1ce0, 230}, {0x1ce2, 0x1ce8, 1}, {0x1ced, 0x1ced, 220}, {0x1cf4, 0x1cf4, 230}, {0x1cf8, 0x1cf9, 230}, {0x1dc0, 0x1dc1, 230}, {0x1dc2, 0x1dc2, 220}, {0x1dc3, 0x1dc9, 230}, {0x1dca, 0x1dca, 220}, {0x1dcb, 0x1dcc, 230}, {0x1dcd, 0x1dcd, 234}, {0x1dce, 0x1dce, 214}, {0x1dcf, 0x1dcf, 220}, {0x1dd0, 0x1dd0, 202}, {0x1dd1, 0x1df5, 230}, {0x1df6, 0x1df6, 232}, {0x1df7, 0x1df8, 228}, {0x1df9, 0x1df9, 220}, {0x1dfa, 0x1dfa, 218}, {0x1dfb, 0x1dfb, 230}, {0x1dfc, 0x1dfc, 233}, {0x1dfd, 0x1dfd, 220}, {0x1dfe, 0x1dfe, 230}, {0x1dff, 0x1dff, 220}, {0x20d0, 0x20d1, 230}, {0x20d2, 0x20d3, 1}, {0x20d4, 0x20d7, 230}, {0x20d8, 0x20da, 1}, {0x20db, 0x20dc, 230}, {0x20e1, 0x20e1, 230}, {0x20e5, 0x20e6, 1}, {0x20e7, 0x20e7, 230}, {0x20e8, 0x20e8, 220}, {0x20e9, 0x20e9, 230}, {0x20ea, 0x20eb, 1}, {0x20ec, 0x20ef, 220}, {0x20f0, 0x20f0, 230}, {0x2cef, 0x2cf1, 230}, {0x2d7f, 0x2d7f, 9}, {0x2de0, 0x2dff, 230}, {0x302a, 0x302a, 218}, {0x302b, 0x302b, 228}, {0x302c, 0x302c, 232}, {0x302d, 0x302d, 222}, {0x302e, 0x302f, 224}, {0x3099, 0x309a, 8}, {0xa66f, 0xa66f, 230}, {0xa674, 0xa67d, 230}, {0xa69e, 0xa69f, 230}, {0xa6f0, 0xa6f1, 230}, {0xa806, 0xa806, 9}, {0xa82c, 0xa82c, 9}, {0xa8c4, 0xa8c4, 9}, {0xa8e0, 0xa8f1, 230}, {0xa92b, 0xa92d, 220}, {0xa953, 0xa953, 9}, {0xa9b3, 0xa9b3, 7}, {0xa9c0, 0xa9c0, 9}, {0xaab0, 0xaab0, 230}, {0xaab2, 0xaab3, 230}, {0xaab4, 0xaab4, 220}, {0xaab7, 0xaab8, 230}, {0xaabe, 0xaabf, 230}, {0xaac1, 0xaac1, 230}, {0xaaf6, 0xaaf6, 9}, {0xabed, 0xabed, 9}, {0xfb1e, 0xfb1e, 26}, {0xfe20, 0xfe26, 230}, {0xfe27, 0xfe2d, 220}, {0xfe2e, 0xfe2f, 230}, {0x101fd, 0x101fd, 220}, {0x102e0, 0x102e0, 220}, {0x10376, 0x1037a, 230}, {0x10a0d, 0x10a0d, 220}, {0x10a0f, 0x10a0f, 230}, {0x10a38, 0x10a38, 230}, {0x10a39, 0x10a39, 1}, {0x10a3a, 0x10a3a, 220}, {0x10a3f, 0x10a3f, 9}, {0x10ae5, 0x10ae5, 230}, {0x10ae6, 0x10ae6, 220}, {0x10d24, 0x10d27, 230}, {0x10d69, 0x10d6d, 230}, {0x10eab, 0x10eac, 230}, {0x10efa, 0x10efb, 220}, {0x10efd, 0x10eff, 220}, {0x10f46, 0x10f47, 220}, {0x10f48, 0x10f4a, 230}, {0x10f4b, 0x10f4b, 220}, {0x10f4c, 0x10f4c, 230}, {0x10f4d, 0x10f50, 220}, {0x10f82, 0x10f82, 230}, {0x10f83, 0x10f83, 220}, {0x10f84, 0x10f84, 230}, {0x10f85, 0x10f85, 220}, {0x11046, 0x11046, 9}, {0x11070, 0x11070, 9}, {0x1107f, 0x1107f, 9}, {0x110b9, 0x110b9, 9}, {0x110ba, 0x110ba, 7}, {0x11100, 0x11102, 230}, {0x11133, 0x11134, 9}, {0x11173, 0x11173, 7}, {0x111c0, 0x111c0, 9}, {0x111ca, 0x111ca, 7}, {0x11235, 0x11235, 9}, {0x11236, 0x11236, 7}, {0x112e9, 0x112e9, 7}, {0x112ea, 0x112ea, 9}, {0x1133b, 0x1133c, 7}, {0x1134d, 0x1134d, 9}, {0x11366, 0x1136c, 230}, {0x11370, 0x11374, 230}, {0x113ce, 0x113d0, 9}, {0x11442, 0x11442, 9}, {0x11446, 0x11446, 7}, {0x1145e, 0x1145e, 230}, {0x114c2, 0x114c2, 9}, {0x114c3, 0x114c3, 7}, {0x115bf, 0x115bf, 9}, {0x115c0, 0x115c0, 7}, {0x1163f, 0x1163f, 9}, {0x116b6, 0x116b6, 9}, {0x116b7, 0x116b7, 7}, {0x1172b, 0x1172b, 9}, {0x11839, 0x11839, 9}, {0x1183a, 0x1183a, 7}, {0x1193d, 0x1193e, 9}, {0x11943, 0x11943, 7}, {0x119e0, 0x119e0, 9}, {0x11a34, 0x11a34, 9}, {0x11a47, 0x11a47, 9}, {0x11a99, 0x11a99, 9}, {0x11c3f, 0x11c3f, 9}, {0x11d42, 0x11d42, 7}, {0x11d44, 0x11d45, 9}, {0x11d97, 0x11d97, 9}, {0x11f41, 0x11f42, 9}, {0x1612f, 0x1612f, 9}, {0x16af0, 0x16af4, 1}, {0x16b30, 0x16b36, 230}, {0x16ff0, 0x16ff1, 6}, {0x1bc9e, 0x1bc9e, 1}, {0x1d165, 0x1d166, 216}, {0x1d167, 0x1d169, 1}, {0x1d16d, 0x1d16d, 226}, {0x1d16e, 0x1d172, 216}, {0x1d17b, 0x1d182, 220}, {0x1d185, 0x1d189, 230}, {0x1d18a, 0x1d18b, 220}, {0x1d1aa, 0x1d1ad, 230}, {0x1d242, 0x1d244, 230}, {0x1e000, 0x1e006, 230}, {0x1e008, 0x1e018, 230}, {0x1e01b, 0x1e021, 230}, {0x1e023, 0x1e024, 230}, {0x1e026, 0x1e02a, 230}, {0x1e08f, 0x1e08f, 230}, {0x1e130, 0x1e136, 230}, {0x1e2ae, 0x1e2ae, 230}, {0x1e2ec, 0x1e2ef, 230}, {0x1e4ec, 0x1e4ed, 232}, {0x1e4ee, 0x1e4ee, 220}, {0x1e4ef, 0x1e4ef, 230}, {0x1e5ee, 0x1e5ee, 230}, {0x1e5ef, 0x1e5ef, 220}, {0x1e6e3, 0x1e6e3, 230}, {0x1e6e6, 0x1e6e6, 230}, {0x1e6ee, 0x1e6ef, 230}, {0x1e6f5, 0x1e6f5, 230}, {0x1e8d0, 0x1e8d6, 220}, {0x1e944, 0x1e949, 230}, {0x1e94a, 0x1e94a, 7}, };
    struct Decomposition {
        uint32_t code, first, second;
    };
    constexpr Decomposition decompositions[] = { {0xc0, 0x41, 0x300}, {0xc1, 0x41, 0x301}, {0xc2, 0x41, 0x302}, {0xc3, 0x41, 0x303}, {0xc4, 0x41, 0x308}, {0xc5, 0x41, 0x30a}, {0xc7, 0x43, 0x327}, {0xc8, 0x45, 0x300}, {0xc9, 0x45, 0x301}, {0xca, 0x45, 0x302}, {0xcb, 0x45, 0x308}, {0xcc, 0x49, 0x300}, {0xcd, 0x49, 0x301}, {0xce, 0x49, 0x302}, {0xcf, 0x49, 0x308}, {0xd1, 0x4e, 0x303}, {0xd2, 0x4f, 0x300}, {0xd3, 0x4f, 0x301}, {0xd4, 0x4f, 0x302}, {0xd5, 0x4f, 0x303}, {0xd6, 0x4f, 0x308}, {0xd9, 0x55, 0x300}, {0xda, 0x55, 0x301}, {0xdb, 0x55, 0x302}, {0xdc, 0x55, 0x308}, {0xdd, 0x59, 0x301}, {0xe0, 0x61, 0x300}, {0xe1, 0x61, 0x301}, {0xe2, 0x61, 0x302}, {0xe3, 0x61, 0x303}, {0xe4, 0x61, 0x308}, {0xe5, 0x61, 0x30a}, {0xe7, 0x63, 0x327}, {0xe8, 0x65, 0x300}, {0xe9, 0x65, 0x301}, {0xea, 0x65, 0x302}, {0xeb, 0x65, 0x308}, {0xec, 0x69, 0x300}, {0xed, 0x69, 0x301}, {0xee, 0x69, 0x302}, {0xef, 0x69, 0x308}, {0xf1, 0x6e, 0x303}, {0xf2, 0x6f, 0x300}, {0xf3, 0x6f, 0x301}, {0xf4, 0x6f, 0x302}, {0xf5, 0x6f, 0x303}, {0xf6, 0x6f, 0x308}, {0xf9, 0x75, 0x300}, {0xfa, 0x75, 0x301}, {0xfb, 0x75, 0x302}, {0xfc, 0x75, 0x308}, {0xfd, 0x79, 0x301}, {0xff, 0x79, 0x308}, {0x100, 0x41, 0x304}, {0x101, 0x61, 0x304}, {0x102, 0x41, 0x306}, {0x103, 0x61, 0x306}, {0x104, 0x41, 0x328}, {0x105, 0x61, 0x328}, {0x106, 0x43, 0x301}, {0x107, 0x63, 0x301}, {0x108, 0x43, 0x302}, {0x109, 0x63, 0x302}, {0x10a, 0x43, 0x307}, {0x10b, 0x63, 0x307}, {0x10c, 0x43, 0x30c}, {0x10d, 0x63, 0x30c}, {0x10e, 0x44, 0x30c}, {0x10f, 0x64, 0x30c}, {0x112, 0x45, 0x304}, {0x113, 0x65, 0x304}, {0x114, 0x45, 0x306}, {0x115, 0x65, 0x306}, {0x116, 0x45, 0x307}, {0x117, 0x65, 0x307}, {0x118, 0x45, 0x328}, {0x119, 0x65, 0x328}, {0x11a, 0x45, 0x30c}, {0x11b, 0x65, 0x30c}, {0x11c, 0x47, 0x302}, {0x11d, 0x67, 0x302}, {0x11e, 0x47, 0x306}, {0x11f, 0x67, 0x306}, {0x120, 0x47, 0x307}, {0x121, 0x67, 0x307}, {0x122, 0x47, 0x327}, {0x123, 0x67, 0x327}, {0x124, 0x48, 0x302}, {0x125, 0x68, 0x302}, {0x128, 0x49, 0x303}, {0x129, 0x69, 0x303}, {0x12a, 0x49, 0x304}, {0x12b, 0x69, 0x304}, {0x12c, 0x49, 0x306}, {0x12d, 0x69, 0x306}, {0x12e, 0x49, 0x328}, {0x12f, 0x69, 0x328}, {0x130, 0x49, 0x307}, {0x134, 0x4a, 0x302}, {0x135, 0x6a, 0x302}, {0x136, 0x4b, 0x327}, {0x137, 0x6b, 0x327}, {0x139, 0x4c, 0x301}, {0x13a, 0x6c, 0x301}, {0x13b, 0x4c, 0x327}, {0x13c, 0x6c, 0x327}, {0x13d, 0x4c, 0x30c}, {0x13e, 0x6c, 0x30c}, {0x143, 0x4e, 0x301}, {0x144, 0x6e, 0x301}, {0x145, 0x4e, 0x327}, {0x146, 0x6e, 0x327}, {0x147, 0x4e, 0x30c}, {0x148, 0x6e, 0x30c}, {0x14c, 0x4f, 0x304}, {0x14d, 0x6f, 0x304}, {0x14e, 0x4f, 0x306}, {0x14f, 0x6f, 0x306}, {0x150, 0x4f, 0x30b}, {0x151, 0x6f, 0x30b}, {0x154, 0x52, 0x301}, {0x155, 0x72, 0x301}, {0x156, 0x52, 0x327}, {0x157, 0x72, 0x327}, {0x158, 0x52, 0x30c}, {0x159, 0x72, 0x30c}, {0x15a, 0x53, 0x301}, {0x15b, 0x73, 0x301}, {0x15c, 0x53, 0x302}, {0x15d, 0x73, 0x302}, {0x15e, 0x53, 0x327}, {0x15f, 0x73, 0x327}, {0x160, 0x53, 0x30c}, {0x161, 0x73, 0x30c}, {0x162, 0x54, 0x327}, {0x163, 0x74, 0x327}, {0x164, 0x54, 0x30c}, {0x165, 0x74, 0x30c}, {0x168, 0x55, 0x303}, {0x169, 0x75, 0x303}, {0x16a, 0x55, 0x304}, {0x16b, 0x75, 0x304}, {0x16c, 0x55, 0x306}, {0x16d, 0x75, 0x306}, {0x16e, 0x55, 0x30a}, {0x16f, 0x75, 0x30a}, {0x170, 0x55, 0x30b}, {0x171, 0x75, 0x30b}, {0x172, 0x55, 0x328}, {0x173, 0x75, 0x328}, {0x174, 0x57, 0x302}, {0x175, 0x77, 0x302}, {0x176, 0x59, 0x302}, {0x177, 0x79, 0x302}, {0x178, 0x59, 0x308}, {0x179, 0x5a, 0x301}, {0x17a, 0x7a, 0x301}, {0x17b, 0x5a, 0x307}, {0x17c, 0x7a, 0x307}, {0x17d, 0x5a, 0x30c}, {0x17e, 0x7a, 0x30c}, {0x1a0, 0x4f, 0x31b}, {0x1a1, 0x6f, 0x31b}, {0x1af, 0x55, 0x31b}, {0x1b0, 0x75, 0x31b}, {0x1cd, 0x41, 0x30c}, {0x1ce, 0x61, 0x30c}, {0x1cf, 0x49, 0x30c}, {0x1d0, 0x69, 0x30c}, {0x1d1, 0x4f, 0x30c}, {0x1d2, 0x6f, 0x30c}, {0x1d3, 0x55, 0x30c}, {0x1d4, 0x75, 0x30c}, {0x1d5, 0xdc, 0x304}, {0x1d6, 0xfc, 0x304}, {0x1d7, 0xdc, 0x301}, {0x1d8, 0xfc, 0x301}, {0x1d9, 0xdc, 0x30c}, {0x1da, 0xfc, 0x30c}, {0x1db, 0xdc, 0x300}, {0x1dc, 0xfc, 0x300}, {0x1de, 0xc4, 0x304}, {0x1df, 0xe4, 0x304}, {0x1e0, 0x226, 0x304}, {0x1e1, 0x227, 0x304}, {0x1e2, 0xc6, 0x304}, {0x1e3, 0xe6, 0x304}, {0x1e6, 0x47, 0x30c}, {0x1e7, 0x67, 0x30c}, {0x1e8, 0x4b, 0x30c}, {0x1e9, 0x6b, 0x30c}, {0x1ea, 0x4f, 0x328}, {0x1eb, 0x6f, 0x328}, {0x1ec, 0x1ea, 0x304}, {0x1ed, 0x1eb, 0x304}, {0x1ee, 0x1b7, 0x30c}, {0x1ef, 0x292, 0x30c}, {0x1f0, 0x6a, 0x30c}, {0x1f4, 0x47, 0x301}, {0x1f5, 0x67, 0x301}, {0x1f8, 0x4e, 0x300}, {0x1f9, 0x6e, 0x300}, {0x1fa, 0xc5, 0x301}, {0x1fb, 0xe5, 0x301}, {0x1fc, 0xc6, 0x301}, {0x1fd, 0xe6, 0x301}, {0x1fe, 0xd8, 0x301}, {0x1ff, 0xf8, 0x301}, {0x200, 0x41, 0x30f}, {0x201, 0x61, 0x30f}, {0x202, 0x41, 0x311}, {0x203, 0x61, 0x311}, {0x204, 0x45, 0x30f}, {0x205, 0x65, 0x30f}, {0x206, 0x45, 0x311}, {0x207, 0x65, 0x311}, {0x208, 0x49, 0x30f}, {0x209, 0x69, 0x30f}, {0x20a, 0x49, 0x311}, {0x20b, 0x69, 0x311}, {0x20c, 0x4f, 0x30f}, {0x20d, 0x6f, 0x30f}, {0x20e, 0x4f, 0x311}, {0x20f, 0x6f, 0x311}, {0x210, 0x52, 0x30f}, {0x211, 0x72, 0x30f}, {0x212, 0x52, 0x311}, {0x213, 0x72, 0x311}, {0x214, 0x55, 0x30f}, {0x215, 0x75, 0x30f}, {0x216, 0x55, 0x311}, {0x217, 0x75, 0x311}, {0x218, 0x53, 0x326}, {0x219, 0x73, 0x326}, {0x21a, 0x54, 0x326}, {0x21b, 0x74, 0x326}, {0x21e, 0x48, 0x30c}, {0x21f, 0x68, 0x30c}, {0x226, 0x41, 0x307}, {0x227, 0x61, 0x307}, {0x228, 0x45, 0x327}, {0x229, 0x65, 0x327}, {0x22a, 0xd6, 0x304}, {0x22b, 0xf6, 0x304}, {0x22c, 0xd5, 0x304}, {0x22d, 0xf5, 0x304}, {0x22e, 0x4f, 0x307}, {0x22f, 0x6f, 0x307}, {0x230, 0x22e, 0x304}, {0x231, 0x22f, 0x304}, {0x232, 0x59, 0x304}, {0x233, 0x79, 0x304}, {0x340, 0x300, 0x0}, {0x341, 0x301, 0x0}, {0x343, 0x313, 0x0}, {0x344, 0x308, 0x301}, {0x374, 0x2b9, 0x0}, {0x37e, 0x3b, 0x0}, {0x385, 0xa8, 0x301}, {0x386, 0x391, 0x301}, {0x387, 0xb7, 0x0}, {0x388, 0x395, 0x301}, {0x389, 0x397, 0x301}, {0x38a, 0x399, 0x301}, {0x38c, 0x39f, 0x301}, {0x38e, 0x3a5, 0x301}, {0x38f, 0x3a9, 0x301}, {0x390, 0x3ca, 0x301}, {0x3aa, 0x399, 0x308}, {0x3ab, 0x3a5, 0x308}, {0x3ac, 0x3b1, 0x301}, {0x3ad, 0x3b5, 0x301}, {0x3ae, 0x3b7, 0x301}, {0x3af, 0x3b9, 0x301}, {0x3b0, 0x3cb, 0x301}, {0x3ca, 0x3b9, 0x308}, {0x3cb, 0x3c5, 0x308}, {0x3cc, 0x3bf, 0x301}, {0x3cd, 0x3c5, 0x301}, {0x3ce, 0x3c9, 0x301}, {0x3d3, 0x3d2, 0x301}, {0x3d4, 0x3d2, 0x308}, {0x400, 0x415, 0x300}, {0x401, 0x415, 0x308}, {0x403, 0x413, 0x301}, {0x407, 0x406, 0x308}, {0x40c, 0x41a, 0x301}, {0x40d, 0x418, 0x300}, {0x40e, 0x423, 0x306}, {0x419, 0x418, 0x306}, {0x439, 0x438, 0x306}, {0x450, 0x435, 0x300}, {0x451, 0x435, 0x308}, {0x453, 0x433, 0x301}, {0x457, 0x456, 0x308}, {0x45c, 0x43a, 0x301}, {0x45d, 0x438, 0x300}, {0x45e, 0x443, 0x306}, {0x476, 0x474, 0x30f}, {0x477, 0x475, 0x30f}, {0x4c1, 0x416, 0x306}, {0x4c2, 0x436, 0x306}, {0x4d0, 0x410, 0x306}, {0x4d1, 0x430, 0x306}, {0x4d2, 0x410, 0x308}, {0x4d3, 0x430, 0x308}, {0x4d6, 0x415, 0x306}, {0x4d7, 0x435, 0x306}, {0x4da, 0x4d8, 0x308}, {0x4db, 0x4d9, 0x308}, {0x4dc, 0x416, 0x308}, {0x4dd, 0x436, 0x308}, {0x4de, 0x417, 0x308}, {0x4df, 0x437, 0x308}, {0x4e2, 0x418, 0x304}, {0x4e3, 0x438, 0x304}, {0x4e4, 0x418, 0x308}, {0x4e5, 0x438, 0x308}, {0x4e6, 0x41e, 0x308}, {0x4e7, 0x43e, 0x308}, {0x4ea, 0x4e8, 0x308}, {0x4eb, 0x4e9, 0x308}, {0x4ec, 0x42d, 0x308}, {0x4ed, 0x44d, 0x308}, {0x4ee, 0x423, 0x304}, {0x4ef, 0x443, 0x304}, {0x4f0, 0x423, 0x308}, {0x4f1, 0x443, 0x308}, {0x4f2, 0x423, 0x30b}, {0x4f3, 0x443, 0x30b}, {0x4f4, 0x427, 0x308}, {0x4f5, 0x447, 0x308}, {0x4f8, 0x42b, 0x308}, {0x4f9, 0x44b, 0x308}, {0x622, 0x627, 0x653}, {0x623, 0x627, 0x654}, {0x624, 0x648, 0x654}, {0x625, 0x627, 0x655}, {0x626, 0x64a, 0x654}, {0x6c0, 0x6d5, 0x654}, {0x6c2, 0x6c1, 0x654}, {0x6d3, 0x6d2, 0x654}, {0x929, 0x928, 0x93c}, {0x931, 0x930, 0x93c}, {0x934, 0x933, 0x93c}, {0x958, 0x915, 0x93c}, {0x959, 0x916, 0x93c}, {0x95a, 0x917, 0x93c}, {0x95b, 0x91c, 0x93c}, {0x95c, 0x921, 0x93c}, {0x95d, 0x922, 0x93c}, {0x95e, 0x92b, 0x93c}, {0x95f, 0x92f, 0x93c}, {0x9cb, 0x9c7, 0x9be}, {0x9cc, 0x9c7, 0x9d7}, {0x9dc, 0x9a1, 0x9bc}, {0x9dd, 0x9a2, 0x9bc}, {0x9df, 0x9af, 0x9bc}, {0xa33, 0xa32, 0xa3c}, {0xa36, 0xa38, 0xa3c}, {0xa59, 0xa16, 0xa3c}, {0xa5a, 0xa17, 0xa3c}, {0xa5b, 0xa1c, 0xa3c}, {0xa5e, 0xa2b, 0xa3c}, {0xb48, 0xb47, 0xb56}, {0xb4b, 0xb47, 0xb3e}, {0xb4c, 0xb47, 0xb57}, {0xb5c, 0xb21, 0xb3c}, {0xb5d, 0xb22, 0xb3c}, {0xb94, 0xb92, 0xbd7}, {0xbca, 0xbc6, 0xbbe}, {0xbcb, 0xbc7, 0xbbe}, {0xbcc, 0xbc6, 0xbd7}, {0xc48, 0xc46, 0xc56}, {0xcc0, 0xcbf, 0xcd5}, {0xcc7, 0xcc6, 0xcd5}, {0xcc8, 0xcc6, 0xcd6}, {0xcca, 0xcc6, 0xcc2}, {0xccb, 0xcca, 0xcd5}, {0xd4a, 0xd46, 0xd3e}, {0xd4b, 0xd47, 0xd3e}, {0xd4c, 0xd46, 0xd57}, {0xdda, 0xdd9, 0xdca}, {0xddc, 0xdd9, 0xdcf}, {0xddd, 0xddc, 0xdca}, {0xdde, 0xdd9, 0xddf}, {0xf43, 0xf42, 0xfb7}, {0xf4d, 0xf4c, 0xfb7}, {0xf52, 0xf51, 0xfb7}, {0xf57, 0xf56, 0xfb7}, {0xf5c, 0xf5b, 0xfb7}, {0xf69, 0xf40, 0xfb5}, {0xf73, 0xf71, 0xf72}, {0xf75, 0xf71, 0xf74}, {0xf76, 0xfb2, 0xf80}, {0xf78, 0xfb3, 0xf80}, {0xf81, 0xf71, 0xf80}, {0xf93, 0xf92, 0xfb7}, {0xf9d, 0xf9c, 0xfb7}, {0xfa2, 0xfa1, 0xfb7}, {0xfa7, 0xfa6, 0xfb7}, {0xfac, 0xfab, 0xfb7}, {0xfb9, 0xf90, 0xfb5}, {0x1026, 0x1025, 0x102e}, {0x1b06, 0x1b05, 0x1b35}, {0x1b08, 0x1b07, 0x1b35}, {0x1b0a, 0x1b09, 0x1b35}, {0x1b0c, 0x1b0b, 0x1b35}, {0x1b0e, 0x1b0d, 0x1b35}, {0x1b12, 0x1b11, 0x1b35}, {0x1b3b, 0x1b3a, 0x1b35}, {0x1b3d, 0x1b3c, 0x1b35}, {0x1b40, 0x1b3e, 0x1b35}, {0x1b41, 0x1b3f, 0x1b35}, {0x1b43, 0x1b42, 0x1b35}, {0x1e00, 0x41, 0x325}, {0x1e01, 0x61, 0x325}, {0x1e02, 0x42, 0x307}, {0x1e03, 0x62, 0x307}, {0x1e04, 0x42, 0x323}, {0x1e05, 0x62, 0x323}, {0x1e06, 0x42, 0x331}, {0x1e07, 0x62, 0x331}, {0x1e08, 0xc7, 0x301}, {0x1e09, 0xe7, 0x301}, {0x1e0a, 0x44, 0x307}, {0x1e0b, 0x64, 0x307}, {0x1e0c, 0x44, 0x323}, {0x1e0d, 0x64, 0x323}, {0x1e0e, 0x44, 0x331}, {0x1e0f, 0x64, 0x331}, {0x1e10, 0x44, 0x327}, {0x1e11, 0x64, 0x327}, {0x1e12, 0x44, 0x32d}, {0x1e13, 0x64, 0x32d}, {0x1e14, 0x112, 0x300}, {0x1e15, 0x113, 0x300}, {0x1e16, 0x112, 0x301}, {0x1e17, 0x113, 0x301}, {0x1e18, 0x45, 0x32d}, {0x1e19, 0x65, 0x32d}, {0x1e1a, 0x45, 0x330}, {0x1e1b, 0x65, 0x330}, {0x1e1c, 0x228, 0x306}, {0x1e1d, 0x229, 0x306}, {0x1e1e, 0x46, 0x307}, {0x1e1f, 0x66, 0x307}, {0x1e20, 0x47, 0x304}, {0x1e21, 0x67, 0x304}, {0x1e22, 0x48, 0x307}, {0x1e23, 0x68, 0x307}, {0x1e24, 0x48, 0x323}, {0x1e25, 0x68, 0x323}, {0x1e26, 0x48, 0x308}, {0x1e27, 0x68, 0x308}, {0x1e28, 0x48, 0x327}, {0x1e29, 0x68, 0x327}, {0x1e2a, 0x48, 0x32e}, {0x1e2b, 0x68, 0x32e}, {0x1e2c, 0x49, 0x330}, {0x1e2d, 0x69, 0x330}, {0x1e2e, 0xcf, 0x301}, {0x1e2f, 0xef, 0x301}, {0x1e30, 0x4b, 0x301}, {0x1e31, 0x6b, 0x301}, {0x1e32, 0x4b, 0x323}, {0x1e33, 0x6b, 0x323}, {0x1e34, 0x4b, 0x331}, {0x1e35, 0x6b, 0x331}, {0x1e36, 0x4c, 0x323}, {0x1e37, 0x6c, 0x323}, {0x1e38, 0x1e36, 0x304}, {0x1e39, 0x1e37, 0x304}, {0x1e3a, 0x4c, 0x331}, {0x1e3b, 0x6c, 0x331}, {0x1e3c, 0x4c, 0x32d}, {0x1e3d, 0x6c, 0x32d}, {0x1e3e, 0x4d, 0x301}, {0x1e3f, 0x6d, 0x301}, {0x1e40, 0x4d, 0x307}, {0x1e41, 0x6d, 0x307}, {0x1e42, 0x4d, 0x323}, {0x1e43, 0x6d, 0x323}, {0x1e44, 0x4e, 0x307}, {0x1e45, 0x6e, 0x307}, {0x1e46, 0x4e, 0x323}, {0x1e47, 0x6e, 0x323}, {0x1e48, 0x4e, 0x331}, {0x1e49, 0x6e, 0x331}, {0x1e4a, 0x4e, 0x32d}, {0x1e4b, 0x6e, 0x32d}, {0x1e4c, 0xd5, 0x301}, {0x1e4d, 0xf5, 0x301}, {0x1e4e, 0xd5, 0x308}, {0x1e4f, 0xf5, 0x308}, {0x1e50, 0x14c, 0x300}, {0x1e51, 0x14d, 0x300}, {0x1e52, 0x14c, 0x301}, {0x1e53, 0x14d, 0x301}, {0x1e54, 0x50, 0x301}, {0x1e55, 0x70, 0x301}, {0x1e56, 0x50, 0x307}, {0x1e57, 0x70, 0x307}, {0x1e58, 0x52, 0x307}, {0x1e59, 0x72, 0x307}, {0x1e5a, 0x52, 0x323}, {0x1e5b, 0x72, 0x323}, {0x1e5c, 0x1e5a, 0x304}, {0x1e5d, 0x1e5b, 0x304}, {0x1e5e, 0x52, 0x331}, {0x1e5f, 0x72, 0x331}, {0x1e60, 0x53, 0x307}, {0x1e61, 0x73, 0x307}, {0x1e62, 0x53, 0x323}, {0x1e63, 0x73, 0x323}, {0x1e64, 0x15a, 0x307}, {0x1e65, 0x15b, 0x307}, {0x1e66, 0x160, 0x307}, {0x1e67, 0x161, 0x307}, {0x1e68, 0x1e62, 0x307}, {0x1e69, 0x1e63, 0x307}, {0x1e6a, 0x54, 0x307}, {0x1e6b, 0x74, 0x307}, {0x1e6c, 0x54, 0x323}, {0x1e6d, 0x74, 0x323}, {0x1e6e, 0x54, 0x331}, {0x1e6f, 0x74, 0x331}, {0x1e70, 0x54, 0x32d}, {0x1e71, 0x74, 0x32d}, {0x1e72, 0x55, 0x324}, {0x1e73, 0x75, 0x324}, {0x1e74, 0x55, 0x330}, {0x1e75, 0x75, 0x330}, {0x1e76, 0x55, 0x32d}, {0x1e77, 0x75, 0x32d}, {0x1e78, 0x168, 0x301}, {0x1e79, 0x169, 0x301}, {0x1e7a, 0x16a, 0x308}, {0x1e7b, 0x16b, 0x308}, {0x1e7c, 0x56, 0x303}, {0x1e7d, 0x76, 0x303}, {0x1e7e, 0x56, 0x323}, {0x1e7f, 0x76, 0x323}, {0x1e80, 0x57, 0x300}, {0x1e81, 0x77, 0x300}, {0x1e82, 0x57, 0x301}, {0x1e83, 0x77, 0x301}, {0x1e84, 0x57, 0x308}, {0x1e85, 0x77, 0x308}, {0x1e86, 0x57, 0x307}, {0x1e87, 0x77, 0x307}, {0x1e88, 0x57, 0x323}, {0x1e89, 0x77, 0x323}, {0x1e8a, 0x58, 0x307}, {0x1e8b, 0x78, 0x307}, {0x1e8c, 0x58, 0x308}, {0x1e8d, 0x78, 0x308}, {0x1e8e, 0x59, 0x307}, {0x1e8f, 0x79, 0x307}, {0x1e90, 0x5a, 0x302}, {0x1e91, 0x7a, 0x302}, {0x1e92, 0x5a, 0x323}, {0x1e93, 0x7a, 0x323}, {0x1e94, 0x5a, 0x331}, {0x1e95, 0x7a, 0x331}, {0x1e96, 0x68, 0x331}, {0x1e97, 0x74, 0x308}, {0x1e98, 0x77, 0x30a}, {0x1e99, 0x79, 0x30a}, {0x1e9b, 0x17f, 0x307}, {0x1ea0, 0x41, 0x323}, {0x1ea1, 0x61, 0x323}, {0x1ea2, 0x41, 0x309}, {0x1ea3, 0x61, 0x309}, {0x1ea4, 0xc2, 0x301}, {0x1ea5, 0xe2, 0x301}, {0x1ea6, 0xc2, 0x300}, {0x1ea7, 0xe2, 0x300}, {0x1ea8, 0xc2, 0x309}, {0x1ea9, 0xe2, 0x309}, {0x1eaa, 0xc2, 0x303}, {0x1eab, 0xe2, 0x303}, {0x1eac, 0x1ea0, 0x302}, {0x1ead, 0x1ea1, 0x302}, {0x1eae, 0x102, 0x301}, {0x1eaf, 0x103, 0x301}, {0x1eb0, 0x102, 0x300}, {0x1eb1, 0x103, 0x300}, {0x1eb2, 0x102, 0x309}, {0x1eb3, 0x103, 0x309}, {0x1eb4, 0x102, 0x303}, {0x1eb5, 0x103, 0x303}, {0x1eb6, 0x1ea0, 0x306}, {0x1eb7, 0x1ea1, 0x306}, {0x1eb8, 0x45, 0x323}, {0x1eb9, 0x65, 0x323}, {0x1eba, 0x45, 0x309}, {0x1ebb, 0x65, 0x309}, {0x1ebc, 0x45, 0x303}, {0x1ebd, 0x65, 0x303}, {0x1ebe, 0xca, 0x301}, {0x1ebf, 0xea, 0x301}, {0x1ec0, 0xca, 0x300}, {0x1ec1, 0xea, 0x300}, {0x1ec2, 0xca, 0x309}, {0x1ec3, 0xea, 0x309}, {0x1ec4, 0xca, 0x303}, {0x1ec5, 0xea, 0x303}, {0x1ec6, 0x1eb8, 0x302}, {0x1ec7, 0x1eb9, 0x302}, {0x1ec8, 0x49, 0x309}, {0x1ec9, 0x69, 0x309}, {0x1eca, 0x49, 0x323}, {0x1ecb, 0x69, 0x323}, {0x1ecc, 0x4f, 0x323}, {0x1ecd, 0x6f, 0x323}, {0x1ece, 0x4f, 0x309}, {0x1ecf, 0x6f, 0x309}, {0x1ed0, 0xd4, 0x301}, {0x1ed1, 0xf4, 0x301}, {0x1ed2, 0xd4, 0x300}, {0x1ed3, 0xf4, 0x300}, {0x1ed4, 0xd4, 0x309}, {0x1ed5, 0xf4, 0x309}, {0x1ed6, 0xd4, 0x303}, {0x1ed7, 0xf4, 0x303}, {0x1ed8, 0x1ecc, 0x302}, {0x1ed9, 0x1ecd, 0x302}, {0x1eda, 0x1a0, 0x301}, {0x1edb, 0x1a1, 0x301}, {0x1edc, 0x1a0, 0x300}, {0x1edd, 0x1a1, 0x300}, {0x1ede, 0x1a0, 0x309}, {0x1edf, 0x1a1, 0x309}, {0x1ee0, 0x1a0, 0x303}, {0x1ee1, 0x1a1, 0x303}, {0x1ee2, 0x1a0, 0x323}, {0x1ee3, 0x1a1, 0x323}, {0x1ee4, 0x55, 0x323}, {0x1ee5, 0x75, 0x323}, {0x1ee6, 0x55, 0x309}, {0x1ee7, 0x75, 0x309}, {0x1ee8, 0x1af, 0x301}, {0x1ee9, 0x1b0, 0x301}, {0x1eea, 0x1af, 0x300}, {0x1eeb, 0x1b0, 0x300}, {0x1eec, 0x1af, 0x309}, {0x1eed, 0x1b0, 0x309}, {0x1eee, 0x1af, 0x303}, {0x1eef, 0x1b0, 0x303}, {0x1ef0, 0x1af, 0x323}, {0x1ef1, 0x1b0, 0x323}, {0x1ef2, 0x59, 0x300}, {0x1ef3, 0x79, 0x300}, {0x1ef4, 0x59, 0x323}, {0x1ef5, 0x79, 0x323}, {0x1ef6, 0x59, 0x309}, {0x1ef7, 0x79, 0x309}, {0x1ef8, 0x59, 0x303}, {0x1ef9, 0x79, 0x303}, {0x1f00, 0x3b1, 0x313}, {0x1f01, 0x3b1, 0x314}, {0x1f02, 0x1f00, 0x300}, {0x1f03, 0x1f01, 0x300}, {0x1f04, 0x1f00, 0x301}, {0x1f05, 0x1f01, 0x301}, {0x1f06, 0x1f00, 0x342}, {0x1f07, 0x1f01, 0x342}, {0x1f08, 0x391, 0x313}, {0x1f09, 0x391, 0x314}, {0x1f0a, 0x1f08, 0x300}, {0x1f0b, 0x1f09, 0x300}, {0x1f0c, 0x1f08, 0x301}, {0x1f0d, 0x1f09, 0x301}, {0x1f0e, 0x1f08, 0x342}, {0x1f0f, 0x1f09, 0x342}, {0x1f10, 0x3b5, 0x313}, {0x1f11, 0x3b5, 0x314}, {0x1f12, 0x1f10, 0x300}, {0x1f13, 0x1f11, 0x300}, {0x1f14, 0x1f10, 0x301}, {0x1f15, 0x1f11, 0x301}, {0x1f18, 0x395, 0x313}, {0x1f19, 0x395, 0x314}, {0x1f1a, 0x1f18, 0x300}, {0x1f1b, 0x1f19, 0x300}, {0x1f1c, 0x1f18, 0x301}, {0x1f1d, 0x1f19, 0x301}, {0x1f20, 0x3b7, 0x313}, {0x1f21, 0x3b7, 0x314}, {0x1f22, 0x1f20, 0x300}, {0x1f23, 0x1f21, 0x300}, {0x1f24, 0x1f20, 0x301}, {0x1f25, 0x1f21, 0x301}, {0x1f26, 0x1f20, 0x342}, {0x1f27, 0x1f21, 0x342}, {0x1f28, 0x397, 0x313}, {0x1f29, 0x397, 0x314}, {0x1f2a, 0x1f28, 0x300}, {0x1f2b, 0x1f29, 0x300}, {0x1f2c, 0x1f28, 0x301}, {0x1f2d, 0x1f29, 0x301}, {0x1f2e, 0x1f28, 0x342}, {0x1f2f, 0x1f29, 0x342}, {0x1f30, 0x3b9, 0x313}, {0x1f31, 0x3b9, 0x314}, {0x1f32, 0x1f30, 0x300}, {0x1f33, 0x1f31, 0x300}, {0x1f34, 0x1f30, 0x301}, {0x1f35, 0x1f31, 0x301}, {0x1f36, 0x1f30, 0x342}, {0x1f37, 0x1f31, 0x342}, {0x1f38, 0x399, 0x313}, {0x1f39, 0x399, 0x314}, {0x1f3a, 0x1f38, 0x300}, {0x1f3b, 0x1f39, 0x300}, {0x1f3c, 0x1f38, 0x301}, {0x1f3d, 0x1f39, 0x301}, {0x1f3e, 0x1f38, 0x342}, {0x1f3f, 0x1f39, 0x342}, {0x1f40, 0x3bf, 0x313}, {0x1f41, 0x3bf, 0x314}, {0x1f42, 0x1f40, 0x300}, {0x1f43, 0x1f41, 0x300}, {0x1f44, 0x1f40, 0x301}, {0x1f45, 0x1f41, 0x301}, {0x1f48, 0x39f, 0x313}, {0x1f49, 0x39f, 0x314}, {0x1f4a, 0x1f48, 0x300}, {0x1f4b, 0x1f49, 0x300}, {0x1f4c, 0x1f48, 0x301}, {0x1f4d, 0x1f49, 0x301}, {0x1f50, 0x3c5, 0x313}, {0x1f51, 0x3c5, 0x314}, {0x1f52, 0x1f50, 0x300}, {0x1f53, 0x1f51, 0x300}, {0x1f54, 0x1f50, 0x301}, {0x1f55, 0x1f51, 0x301}, {0x1f56, 0x1f50, 0x342}, {0x1f57, 0x1f51, 0x342}, {0x1f59, 0x3a5, 0x314}, {0x1f5b, 0x1f59, 0x300}, {0x1f5d, 0x1f59, 0x301}, {0x1f5f, 0x1f59, 0x342}, {0x1f60, 0x3c9, 0x313}, {0x1f61, 0x3c9, 0x314}, {0x1f62, 0x1f60, 0x300}, {0x1f63, 0x1f61, 0x300}, {0x1f64, 0x1f60, 0x301}, {0x1f65, 0x1f61, 0x301}, {0x1f66, 0x1f60, 0x342}, {0x1f67, 0x1f61, 0x342}, {0x1f68, 0x3a9, 0x313}, {0x1f69, 0x3a9, 0x314}, {0x1f6a, 0x1f68, 0x300}, {0x1f6b, 0x1f69, 0x300}, {0x1f6c, 0x1f68, 0x301}, {0x1f6d, 0x1f69, 0x301}, {0x1f6e, 0x1f68, 0x342}, {0x1f6f, 0x1f69, 0x342}, {0x1f70, 0x3b1, 0x300}, {0x1f71, 0x3ac, 0x0}, {0x1f72, 0x3b5, 0x300}, {0x1f73, 0x3ad, 0x0}, {0x1f74, 0x3b7, 0x300}, {0x1f75, 0x3ae, 0x0}, {0x1f76, 0x3b9, 0x300}, {0x1f77, 0x3af, 0x0}, {0x1f78, 0x3bf, 0x300}, {0x1f79, 0x3cc, 0x0}, {0x1f7a, 0x3c5, 0x300}, {0x1f7b, 0x3cd, 0x0}, {0x1f7c, 0x3c9, 0x300}, {0x1f7d, 0x3ce, 0x0}, {0x1f80, 0x1f00, 0x345}, {0x1f81, 0x1f01, 0x345}, {0x1f82, 0x1f02, 0x345}, {0x1f83, 0x1f03, 0x345}, {0x1f84, 0x1f04, 0x345}, {0x1f85, 0x1f05, 0x345}, {0x1f86, 0x1f06, 0x345}, {0x1f87, 0x1f07, 0x345}, {0x1f88, 0x1f08, 0x345}, {0x1f89, 0x1f09, 0x345}, {0x1f8a, 0x1f0a, 0x345}, {0x1f8b, 0x1f0b, 0x345}, {0x1f8c, 0x1f0c, 0x345}, {0x1f8d, 0x1f0d, 0x345}, {0x1f8e, 0x1f0e, 0x345}, {0x1f8f, 0x1f0f, 0x345}, {0x1f90, 0x1f20, 0x345}, {0x1f91, 0x1f21, 0x345}, {0x1f92, 0x1f22, 0x345}, {0x1f93, 0x1f23, 0x345}, {0x1f94, 0x1f24, 0x345}, {0x1f95, 0x1f25, 0x345}, {0x1f96, 0x1f26, 0x345}, {0x1f97, 0x1f27, 0x345}, {0x1f98, 0x1f28, 0x345}, {0x1f99, 0x1f29, 0x345}, {0x1f9a, 0x1f2a, 0x345}, {0x1f9b, 0x1f2b, 0x345}, {0x1f9c, 0x1f2c, 0x345}, {0x1f9d, 0x1f2d, 0x345}, {0x1f9e, 0x1f2e, 0x345}, {0x1f9f, 0x1f2f, 0x345}, {0x1fa0, 0x1f60, 0x345}, {0x1fa1, 0x1f61, 0x345}, {0x1fa2, 0x1f62, 0x345}, {0x1fa3, 0x1f63, 0x345}, {0x1fa4, 0x1f64, 0x345}, {0x1fa5, 0x1f65, 0x345}, {0x1fa6, 0x1f66, 0x345}, {0x1fa7, 0x1f67, 0x345}, {0x1fa8, 0x1f68, 0x345}, {0x1fa9, 0x1f69, 0x345}, {0x1faa, 0x1f6a, 0x345}, {0x1fab, 0x1f6b, 0x345}, {0x1fac, 0x1f6c, 0x345}, {0x1fad, 0x1f6d, 0x345}, {0x1fae, 0x1f6e, 0x345}, {0x1faf, 0x1f6f, 0x345}, {0x1fb0, 0x3b1, 0x306}, {0x1fb1, 0x3b1, 0x304}, {0x1fb2, 0x1f70, 0x345}, {0x1fb3, 0x3b1, 0x345}, {0x1fb4, 0x3ac, 0x345}, {0x1fb6, 0x3b1, 0x342}, {0x1fb7, 0x1fb6, 0x345}, {0x1fb8, 0x391, 0x306}, {0x1fb9, 0x391, 0x304}, {0x1fba, 0x391, 0x300}, {0x1fbb, 0x386, 0x0}, {0x1fbc, 0x391, 0x345}, {0x1fbe, 0x3b9, 0x0}, {0x1fc1, 0xa8, 0x342}, {0x1fc2, 0x1f74, 0x345}, {0x1fc3, 0x3b7, 0x345}, {0x1fc4, 0x3ae, 0x345}, {0x1fc6, 0x3b7, 0x342}, {0x1fc7, 0x1fc6, 0x345}, {0x1fc8, 0x395, 0x300}, {0x1fc9, 0x388, 0x0}, {0x1fca, 0x397, 0x300}, {0x1fcb, 0x389, 0x0}, {0x1fcc, 0x397, 0x345}, {0x1fcd, 0x1fbf, 0x300}, {0x1fce, 0x1fbf, 0x301}, {0x1fcf, 0x1fbf, 0x342}, {0x1fd0, 0x3b9, 0x306}, {0x1fd1, 0x3b9, 0x304}, {0x1fd2, 0x3ca, 0x300}, {0x1fd3, 0x390, 0x0}, {0x1fd6, 0x3b9, 0x342}, {0x1fd7, 0x3ca, 0x342}, {0x1fd8, 0x399, 0x306}, {0x1fd9, 0x399, 0x304}, {0x1fda, 0x399, 0x300}, {0x1fdb, 0x38a, 0x0}, {0x1fdd, 0x1ffe, 0x300}, {0x1fde, 0x1ffe, 0x301}, {0x1fdf, 0x1ffe, 0x342}, {0x1fe0, 0x3c5, 0x306}, {0x1fe1, 0x3c5, 0x304}, {0x1fe2, 0x3cb, 0x300}, {0x1fe3, 0x3b0, 0x0}, {0x1fe4, 0x3c1, 0x313}, {0x1fe5, 0x3c1, 0x314}, {0x1fe6, 0x3c5, 0x342}, {0x1fe7, 0x3cb, 0x342}, {0x1fe8, 0x3a5, 0x306}, {0x1fe9, 0x3a5, 0x304}, {0x1fea, 0x3a5, 0x300}, {0x1feb, 0x38e, 0x0}, {0x1fec, 0x3a1, 0x314}, {0x1fed, 0xa8, 0x300}, {0x1fee, 0x385, 0x0}, {0x1fef, 0x60, 0x0}, {0x1ff2, 0x1f7c, 0x345}, {0x1ff3, 0x3c9, 0x345}, {0x1ff4, 0x3ce, 0x345}, {0x1ff6, 0x3c9, 0x342}, {0x1ff7, 0x1ff6, 0x345}, {0x1ff8, 0x39f, 0x300}, {0x1ff9, 0x38c, 0x0}, {0x1ffa, 0x3a9, 0x300}, {0x1ffb, 0x38f, 0x0}, {0x1ffc, 0x3a9, 0x345}, {0x1ffd, 0xb4, 0x0}, {0x2000, 0x2002, 0x0}, {0x2001, 0x2003, 0x0}, {0x2126, 0x3a9, 0x0}, {0x212a, 0x4b, 0x0}, {0x212b, 0xc5, 0x0}, {0x219a, 0x2190, 0x338}, {0x219b, 0x2192, 0x338}, {0x21ae, 0x2194, 0x338}, {0x21cd, 0x21d0, 0x338}, {0x21ce, 0x21d4, 0x338}, {0x21cf, 0x21d2, 0x338}, {0x2204, 0x2203, 0x338}, {0x2209, 0x2208, 0x338}, {0x220c, 0x220b, 0x338}, {0x2224, 0x2223, 0x338}, {0x2226, 0x2225, 0x338}, {0x2241, 0x223c, 0x338}, {0x2244, 0x2243, 0x338}, {0x2247, 0x2245, 0x338}, {0x2249, 0x2248, 0x338}, {0x2260, 0x3d, 0x338}, {0x2262, 0x2261, 0x338}, {0x226d, 0x224d, 0x338}, {0x226e, 0x3c, 0x338}, {0x226f, 0x3e, 0x338}, {0x2270, 0x2264, 0x338}, {0x2271, 0x2265, 0x338}, {0x2274, 0x2272, 0x338}, {0x2275, 0x2273, 0x338}, {0x2278, 0x2276, 0x338}, {0x2279, 0x2277, 0x338}, {0x2280, 0x227a, 0x338}, {0x2281, 0x227b, 0x338}, {0x2284, 0x2282, 0x338}, {0x2285, 0x2283, 0x338}, {0x2288, 0x2286, 0x338}, {0x2289, 0x2287, 0x338}, {0x22ac, 0x22a2, 0x338}, {0x22ad, 0x22a8, 0x338}, {0x22ae, 0x22a9, 0x338}, {0x22af, 0x22ab, 0x338}, {0x22e0, 0x227c, 0x338}, {0x22e1, 0x227d, 0x338}, {0x22e2, 0x2291, 0x338}, {0x22e3, 0x2292, 0x338}, {0x22ea, 0x22b2, 0x338}, {0x22eb, 0x22b3, 0x338}, {0x22ec, 0x22b4, 0x338}, {0x22ed, 0x22b5, 0x338}, {0x2329, 0x3008, 0x0}, {0x232a, 0x3009, 0x0}, {0x2adc, 0x2add, 0x338}, {0x304c, 0x304b, 0x3099}, {0x304e, 0x304d, 0x3099}, {0x3050, 0x304f, 0x3099}, {0x3052, 0x3051, 0x3099}, {0x3054, 0x3053, 0x3099}, {0x3056, 0x3055, 0x3099}, {0x3058, 0x3057, 0x3099}, {0x305a, 0x3059, 0x3099}, {0x305c, 0x305b, 0x3099}, {0x305e, 0x305d, 0x3099}, {0x3060, 0x305f, 0x3099}, {0x3062, 0x3061, 0x3099}, {0x3065, 0x3064, 0x3099}, {0x3067, 0x3066, 0x3099}, {0x3069, 0x3068, 0x3099}, {0x3070, 0x306f, 0x3099}, {0x3071, 0x306f, 0x309a}, {0x3073, 0x3072, 0x3099}, {0x3074, 0x3072, 0x309a}, {0x3076, 0x3075, 0x3099}, {0x3077, 0x3075, 0x309a}, {0x3079, 0x3078, 0x3099}, {0x307a, 0x3078, 0x309a}, {0x307c, 0x307b, 0x3099}, {0x307d, 0x307b, 0x309a}, {0x3094, 0x3046, 0x3099}, {0x309e, 0x309d, 0x3099}, {0x30ac, 0x30ab, 0x3099}, {0x30ae, 0x30ad, 0x3099}, {0x30b0, 0x30af, 0x3099}, {0x30b2, 0x30b1, 0x3099}, {0x30b4, 0x30b3, 0x3099}, {0x30b6, 0x30b5, 0x3099}, {0x30b8, 0x30b7, 0x3099}, {0x30ba, 0x30b9, 0x3099}, {0x30bc, 0x30bb, 0x3099}, {0x30be, 0x30bd, 0x3099}, {0x30c0, 0x30bf, 0x3099}, {0x30c2, 0x30c1, 0x3099}, {0x30c5, 0x30c4, 0x3099}, {0x30c7, 0x30c6, 0x3099}, {0x30c9, 0x30c8, 0x3099}, {0x30d0, 0x30cf, 0x3099}, {0x30d1, 0x30cf, 0x309a}, {0x30d3, 0x30d2, 0x3099}, {0x30d4, 0x30d2, 0x309a}, {0x30d6, 0x30d5, 0x3099}, {0x30d7, 0x30d5, 0x309a}, {0x30d9, 0x30d8, 0x3099}, {0x30da, 0x30d8, 0x309a}, {0x30dc, 0x30db, 0x3099}, {0x30dd, 0x30db, 0x309a}, {0x30f4, 0x30a6, 0x3099}, {0x30f7, 0x30ef, 0x3099}, {0x30f8, 0x30f0, 0x3099}, {0x30f9, 0x30f1, 0x3099}, {0x30fa, 0x30f2, 0x3099}, {0x30fe, 0x30fd, 0x3099}, {0xf900, 0x8c48, 0x0}, {0xf901, 0x66f4, 0x0}, {0xf902, 0x8eca, 0x0}, {0xf903, 0x8cc8, 0x0}, {0xf904, 0x6ed1, 0x0}, {0xf905, 0x4e32, 0x0}, {0xf906, 0x53e5, 0x0}, {0xf907, 0x9f9c, 0x0}, {0xf908, 0x9f9c, 0x0}, {0xf909, 0x5951, 0x0}, {0xf90a, 0x91d1, 0x0}, {0xf90b, 0x5587, 0x0}, {0xf90c, 0x5948, 0x0}, {0xf90d, 0x61f6, 0x0}, {0xf90e, 0x7669, 0x0}, {0xf90f, 0x7f85, 0x0}, {0xf910, 0x863f, 0x0}, {0xf911, 0x87ba, 0x0}, {0xf912, 0x88f8, 0x0}, {0xf913, 0x908f, 0x0}, {0xf914, 0x6a02, 0x0}, {0xf915, 0x6d1b, 0x0}, {0xf916, 0x70d9, 0x0}, {0xf917, 0x73de, 0x0}, {0xf918, 0x843d, 0x0}, {0xf919, 0x916a, 0x0}, {0xf91a, 0x99f1, 0x0}, {0xf91b, 0x4e82, 0x0}, {0xf91c, 0x5375, 0x0}, {0xf91d, 0x6b04, 0x0}, {0xf91e, 0x721b, 0x0}, {0xf91f, 0x862d, 0x0}, {0xf920, 0x9e1e, 0x0}, {0xf921, 0x5d50, 0x0}, {0xf922, 0x6feb, 0x0}, {0xf923, 0x85cd, 0x0}, {0xf924, 0x8964, 0x0}, {0xf925, 0x62c9, 0x0}, {0xf926, 0x81d8, 0x0}, {0xf927, 0x881f, 0x0}, {0xf928, 0x5eca, 0x0}, {0xf929, 0x6717, 0x0}, {0xf92a, 0x6d6a, 0x0}, {0xf92b, 0x72fc, 0x0}, {0xf92c, 0x90ce, 0x0}, {0xf92d, 0x4f86, 0x0}, {0xf92e, 0x51b7, 0x0}, {0xf92f, 0x52de, 0x0}, {0xf930, 0x64c4, 0x0}, {0xf931, 0x6ad3, 0x0}, {0xf932, 0x7210, 0x0}, {0xf933, 0x76e7, 0x0}, {0xf934, 0x8001, 0x0}, {0xf935, 0x8606, 0x0}, {0xf936, 0x865c, 0x0}, {0xf937, 0x8def, 0x0}, {0xf938, 0x9732, 0x0}, {0xf939, 0x9b6f, 0x0}, {0xf93a, 0x9dfa, 0x0}, {0xf93b, 0x788c, 0x0}, {0xf93c, 0x797f, 0x0}, {0xf93d, 0x7da0, 0x0}, {0xf93e, 0x83c9, 0x0}, {0xf93f, 0x9304, 0x0}, {0xf940, 0x9e7f, 0x0}, {0xf941, 0x8ad6, 0x0}, {0xf942, 0x58df, 0x0}, {0xf943, 0x5f04, 0x0}, {0xf944, 0x7c60, 0x0}, {0xf945, 0x807e, 0x0}, {0xf946, 0x7262, 0x0}, {0xf947, 0x78ca, 0x0}, {0xf948, 0x8cc2, 0x0}, {0xf949, 0x96f7, 0x0}, {0xf94a, 0x58d8, 0x0}, {0xf94b, 0x5c62, 0x0}, {0xf94c, 0x6a13, 0x0}, {0xf94d, 0x6dda, 0x0}, {0xf94e, 0x6f0f, 0x0}, {0xf94f, 0x7d2f, 0x0}, {0xf950, 0x7e37, 0x0}, {0xf951, 0x964b, 0x0}, {0xf952, 0x52d2, 0x0}, {0xf953, 0x808b, 0x0}, {0xf954, 0x51dc, 0x0}, {0xf955, 0x51cc, 0x0}, {0xf956, 0x7a1c, 0x0}, {0xf957, 0x7dbe, 0x0}, {0xf958, 0x83f1, 0x0}, {0xf959, 0x9675, 0x0}, {0xf95a, 0x8b80, 0x0}, {0xf95b, 0x62cf, 0x0}, {0xf95c, 0x6a02, 0x0}, {0xf95d, 0x8afe, 0x0}, {0xf95e, 0x4e39, 0x0}, {0xf95f, 0x5be7, 0x0}, {0xf960, 0x6012, 0x0}, {0xf961, 0x7387, 0x0}, {0xf962, 0x7570, 0x0}, {0xf963, 0x5317, 0x0}, {0xf964, 0x78fb, 0x0}, {0xf965, 0x4fbf, 0x0}, {0xf966, 0x5fa9, 0x0}, {0xf967, 0x4e0d, 0x0}, {0xf968, 0x6ccc, 0x0}, {0xf969, 0x6578, 0x0}, {0xf96a, 0x7d22, 0x0}, {0xf96b, 0x53c3, 0x0}, {0xf96c, 0x585e, 0x0}, {0xf96d, 0x7701, 0x0}, {0xf96e, 0x8449, 0x0}, {0xf96f, 0x8aaa, 0x0}, {0xf970, 0x6bba, 0x0}, {0xf971, 0x8fb0, 0x0}, {0xf972, 0x6c88, 0x0}, {0xf973, 0x62fe, 0x0}, {0xf974, 0x82e5, 0x0}, {0xf975, 0x63a0, 0x0}, {0xf976, 0x7565, 0x0}, {0xf977, 0x4eae, 0x0}, {0xf978, 0x5169, 0x0}, {0xf979, 0x51c9, 0x0}, {0xf97a, 0x6881, 0x0}, {0xf97b, 0x7ce7, 0x0}, {0xf97c, 0x826f, 0x0}, {0xf97d, 0x8ad2, 0x0}, {0xf97e, 0x91cf, 0x0}, {0xf97f, 0x52f5, 0x0}, {0xf980, 0x5442, 0x0}, {0xf981, 0x5973, 0x0}, {0xf982, 0x5eec, 0x0}, {0xf983, 0x65c5, 0x0}, {0xf984, 0x6ffe, 0x0}, {0xf985, 0x792a, 0x0}, {0xf986, 0x95ad, 0x0}, {0xf987, 0x9a6a, 0x0}, {0xf988, 0x9e97, 0x0}, {0xf989, 0x9ece, 0x0}, {0xf98a, 0x529b, 0x0}, {0xf98b, 0x66c6, 0x0}, {0xf98c, 0x6b77, 0x0}, {0xf98d, 0x8f62, 0x0}, {0xf98e, 0x5e74, 0x0}, {0xf98f, 0x6190, 0x0}, {0xf990, 0x6200, 0x0}, {0xf991, 0x649a, 0x0}, {0xf992, 0x6f23, 0x0}, {0xf993, 0x7149, 0x0}, {0xf994, 0x7489, 0x0}, {0xf995, 0x79ca, 0x0}, {0xf996, 0x7df4, 0x0}, {0xf997, 0x806f, 0x0}, {0xf998, 0x8f26, 0x0}, {0xf999, 0x84ee, 0x0}, {0xf99a, 0x9023, 0x0}, {0xf99b, 0x934a, 0x0}, {0xf99c, 0x5217, 0x0}, {0xf99d, 0x52a3, 0x0}, {0xf99e, 0x54bd, 0x0}, {0xf99f, 0x70c8, 0x0}, {0xf9a0, 0x88c2, 0x0}, {0xf9a1, 0x8aaa, 0x0}, {0xf9a2, 0x5ec9, 0x0}, {0xf9a3, 0x5ff5, 0x0}, {0xf9a4, 0x637b, 0x0}, {0xf9a5, 0x6bae, 0x0}, {0xf9a6, 0x7c3e, 0x0}, {0xf9a7, 0x7375, 0x0}, {0xf9a8, 0x4ee4, 0x0}, {0xf9a9, 0x56f9, 0x0}, {0xf9aa, 0x5be7, 0x0}, {0xf9ab, 0x5dba, 0x0}, {0xf9ac, 0x601c, 0x0}, {0xf9ad, 0x73b2, 0x0}, {0xf9ae, 0x7469, 0x0}, {0xf9af, 0x7f9a, 0x0}, {0xf9b0, 0x8046, 0x0}, {0xf9b1, 0x9234, 0x0}, {0xf9b2, 0x96f6, 0x0}, {0xf9b3, 0x9748, 0x0}, {0xf9b4, 0x9818, 0x0}, {0xf9b5, 0x4f8b, 0x0}, {0xf9b6, 0x79ae, 0x0}, {0xf9b7, 0x91b4, 0x0}, {0xf9b8, 0x96b8, 0x0}, {0xf9b9, 0x60e1, 0x0}, {0xf9ba, 0x4e86, 0x0}, {0xf9bb, 0x50da, 0x0}, {0xf9bc, 0x5bee, 0x0}, {0xf9bd, 0x5c3f, 0x0}, {0xf9be, 0x6599, 0x0}, {0xf9bf, 0x6a02, 0x0}, {0xf9c0, 0x71ce, 0x0}, {0xf9c1, 0x7642, 0x0}, {0xf9c2, 0x84fc, 0x0}, {0xf9c3, 0x907c, 0x0}, {0xf9c4, 0x9f8d, 0x0}, {0xf9c5, 0x6688, 0x0}, {0xf9c6, 0x962e, 0x0}, {0xf9c7, 0x5289, 0x0}, {0xf9c8, 0x677b, 0x0}, {0xf9c9, 0x67f3, 0x0}, {0xf9ca, 0x6d41, 0x0}, {0xf9cb, 0x6e9c, 0x0}, {0xf9cc, 0x7409, 0x0}, {0xf9cd, 0x7559, 0x0}, {0xf9ce, 0x786b, 0x0}, {0xf9cf, 0x7d10, 0x0}, {0xf9d0, 0x985e, 0x0}, {0xf9d1, 0x516d, 0x0}, {0xf9d2, 0x622e, 0x0}, {0xf9d3, 0x9678, 0x0}, {0xf9d4, 0x502b, 0x0}, {0xf9d5, 0x5d19, 0x0}, {0xf9d6, 0x6dea, 0x0}, {0xf9d7, 0x8f2a, 0x0}, {0xf9d8, 0x5f8b, 0x0}, {0xf9d9, 0x6144, 0x0}, {0xf9da, 0x6817, 0x0}, {0xf9db, 0x7387, 0x0}, {0xf9dc, 0x9686, 0x0}, {0xf9dd, 0x5229, 0x0}, {0xf9de, 0x540f, 0x0}, {0xf9df, 0x5c65, 0x0}, {0xf9e0, 0x6613, 0x0}, {0xf9e1, 0x674e, 0x0}, {0xf9e2, 0x68a8, 0x0}, {0xf9e3, 0x6ce5, 0x0}, {0xf9e4, 0x7406, 0x0}, {0xf9e5, 0x75e2, 0x0}, {0xf9e6, 0x7f79, 0x0}, {0xf9e7, 0x88cf, 0x0}, {0xf9e8, 0x88e1, 0x0}, {0xf9e9, 0x91cc, 0x0}, {0xf9ea, 0x96e2, 0x0}, {0xf9eb, 0x533f, 0x0}, {0xf9ec, 0x6eba, 0x0}, {0xf9ed, 0x541d, 0x0}, {0xf9ee, 0x71d0, 0x0}, {0xf9ef, 0x7498, 0x0}, {0xf9f0, 0x85fa, 0x0}, {0xf9f1, 0x96a3, 0x0}, {0xf9f2, 0x9c57, 0x0}, {0xf9f3, 0x9e9f, 0x0}, {0xf9f4, 0x6797, 0x0}, {0xf9f5, 0x6dcb, 0x0}, {0xf9f6, 0x81e8, 0x0}, {0xf9f7, 0x7acb, 0x0}, {0xf9f8, 0x7b20, 0x0}, {0xf9f9, 0x7c92, 0x0}, {0xf9fa, 0x72c0, 0x0}, {0xf9fb, 0x7099, 0x0}, {0xf9fc, 0x8b58, 0x0}, {0xf9fd, 0x4ec0, 0x0}, {0xf9fe, 0x8336, 0x0}, {0xf9ff, 0x523a, 0x0}, {0xfa00, 0x5207, 0x0}, {0xfa01, 0x5ea6, 0x0}, {0xfa02, 0x62d3, 0x0}, {0xfa03, 0x7cd6, 0x0}, {0xfa04, 0x5b85, 0x0}, {0xfa05, 0x6d1e, 0x0}, {0xfa06, 0x66b4, 0x0}, {0xfa07, 0x8f3b, 0x0}, {0xfa08, 0x884c, 0x0}, {0xfa09, 0x964d, 0x0}, {0xfa0a, 0x898b, 0x0}, {0xfa0b, 0x5ed3, 0x0}, {0xfa0c, 0x5140, 0x0}, {0xfa0d, 0x55c0, 0x0}, {0xfa10, 0x585a, 0x0}, {0xfa12, 0x6674, 0x0}, {0xfa15, 0x51de, 0x0}, {0xfa16, 0x732a, 0x0}, {0xfa17, 0x76ca, 0x0}, {0xfa18, 0x793c, 0x0}, {0xfa19, 0x795e, 0x0}, {0xfa1a, 0x7965, 0x0}, {0xfa1b, 0x798f, 0x0}, {0xfa1c, 0x9756, 0x0}, {0xfa1d, 0x7cbe, 0x0}, {0xfa1e, 0x7fbd, 0x0}, {0xfa20, 0x8612, 0x0}, {0xfa22, 0x8af8, 0x0}, {0xfa25, 0x9038, 0x0}, {0xfa26, 0x90fd, 0x0}, {0xfa2a, 0x98ef, 0x0}, {0xfa2b, 0x98fc, 0x0}, {0xfa2c, 0x9928, 0x0}, {0xfa2d, 0x9db4, 0x0}, {0xfa2e, 0x90de, 0x0}, {0xfa2f, 0x96b7, 0x0}, {0xfa30, 0x4fae, 0x0}, {0xfa31, 0x50e7, 0x0}, {0xfa32, 0x514d, 0x0}, {0xfa33, 0x52c9, 0x0}, {0xfa34, 0x52e4, 0x0}, {0xfa35, 0x5351, 0x0}, {0xfa36, 0x559d, 0x0}, {0xfa37, 0x5606, 0x0}, {0xfa38, 0x5668, 0x0}, {0xfa39, 0x5840, 0x0}, {0xfa3a, 0x58a8, 0x0}, {0xfa3b, 0x5c64, 0x0}, {0xfa3c, 0x5c6e, 0x0}, {0xfa3d, 0x6094, 0x0}, {0xfa3e, 0x6168, 0x0}, {0xfa3f, 0x618e, 0x0}, {0xfa40, 0x61f2, 0x0}, {0xfa41, 0x654f, 0x0}, {0xfa42, 0x65e2, 0x0}, {0xfa43, 0x6691, 0x0}, {0xfa44, 0x6885, 0x0}, {0xfa45, 0x6d77, 0x0}, {0xfa46, 0x6e1a, 0x0}, {0xfa47, 0x6f22, 0x0}, {0xfa48, 0x716e, 0x0}, {0xfa49, 0x722b, 0x0}, {0xfa4a, 0x7422, 0x0}, {0xfa4b, 0x7891, 0x0}, {0xfa4c, 0x793e, 0x0}, {0xfa4d, 0x7949, 0x0}, {0xfa4e, 0x7948, 0x0}, {0xfa4f, 0x7950, 0x0}, {0xfa50, 0x7956, 0x0}, {0xfa51, 0x795d, 0x0}, {0xfa52, 0x798d, 0x0}, {0xfa53, 0x798e, 0x0}, {0xfa54, 0x7a40, 0x0}, {0xfa55, 0x7a81, 0x0}, {0xfa56, 0x7bc0, 0x0}, {0xfa57, 0x7df4, 0x0}, {0xfa58, 0x7e09, 0x0}, {0xfa59, 0x7e41, 0x0}, {0xfa5a, 0x7f72, 0x0}, {0xfa5b, 0x8005, 0x0}, {0xfa5c, 0x81ed, 0x0}, {0xfa5d, 0x8279, 0x0}, {0xfa5e, 0x8279, 0x0}, {0xfa5f, 0x8457, 0x0}, {0xfa60, 0x8910, 0x0}, {0xfa61, 0x8996, 0x0}, {0xfa62, 0x8b01, 0x0}, {0xfa63, 0x8b39, 0x0}, {0xfa64, 0x8cd3, 0x0}, {0xfa65, 0x8d08, 0x0}, {0xfa66, 0x8fb6, 0x0}, {0xfa67, 0x9038, 0x0}, {0xfa68, 0x96e3, 0x0}, {0xfa69, 0x97ff, 0x0}, {0xfa6a, 0x983b, 0x0}, {0xfa6b, 0x6075, 0x0}, {0xfa6c, 0x242ee, 0x0}, {0xfa6d, 0x8218, 0x0}, {0xfa70, 0x4e26, 0x0}, {0xfa71, 0x51b5, 0x0}, {0xfa72, 0x5168, 0x0}, {0xfa73, 0x4f80, 0x0}, {0xfa74, 0x5145, 0x0}, {0xfa75, 0x5180, 0x0}, {0xfa76, 0x52c7, 0x0}, {0xfa77, 0x52fa, 0x0}, {0xfa78, 0x559d, 0x0}, {0xfa79, 0x5555, 0x0}, {0xfa7a, 0x5599, 0x0}, {0xfa7b, 0x55e2, 0x0}, {0xfa7c, 0x585a, 0x0}, {0xfa7d, 0x58b3, 0x0}, {0xfa7e, 0x5944, 0x0}, {0xfa7f, 0x5954, 0x0}, {0xfa80, 0x5a62, 0x0}, {0xfa81, 0x5b28, 0x0}, {0xfa82, 0x5ed2, 0x0}, {0xfa83, 0x5ed9, 0x0}, {0xfa84, 0x5f69, 0x0}, {0xfa85, 0x5fad, 0x0}, {0xfa86, 0x60d8, 0x0}, {0xfa87, 0x614e, 0x0}, {0xfa88, 0x6108, 0x0}, {0xfa89, 0x618e, 0x0}, {0xfa8a, 0x6160, 0x0}, {0xfa8b, 0x61f2, 0x0}, {0xfa8c, 0x6234, 0x0}, {0xfa8d, 0x63c4, 0x0}, {0xfa8e, 0x641c, 0x0}, {0xfa8f, 0x6452, 0x0}, {0xfa90, 0x6556, 0x0}, {0xfa91, 0x6674, 0x0}, {0xfa92, 0x6717, 0x0}, {0xfa93, 0x671b, 0x0}, {0xfa94, 0x6756, 0x0}, {0xfa95, 0x6b79, 0x0}, {0xfa96, 0x6bba, 0x0}, {0xfa97, 0x6d41, 0x0}, {0xfa98, 0x6edb, 0x0}, {0xfa99, 0x6ecb, 0x0}, {0xfa9a, 0x6f22, 0x0}, {0xfa9b, 0x701e, 0x0}, {0xfa9c, 0x716e, 0x0}, {0xfa9d, 0x77a7, 0x0}, {0xfa9e, 0x7235, 0x0}, {0xfa9f, 0x72af, 0x0}, {0xfaa0, 0x732a, 0x0}, {0xfaa1, 0x7471, 0x0}, {0xfaa2, 0x7506, 0x0}, {0xfaa3, 0x753b, 0x0}, {0xfaa4, 0x761d, 0x0}, {0xfaa5, 0x761f, 0x0}, {0xfaa6, 0x76ca, 0x0}, {0xfaa7, 0x76db, 0x0}, {0xfaa8, 0x76f4, 0x0}, {0xfaa9, 0x774a, 0x0}, {0xfaaa, 0x7740, 0x0}, {0xfaab, 0x78cc, 0x0}, {0xfaac, 0x7ab1, 0x0}, {0xfaad, 0x7bc0, 0x0}, {0xfaae, 0x7c7b, 0x0}, {0xfaaf, 0x7d5b, 0x0}, {0xfab0, 0x7df4, 0x0}, {0xfab1, 0x7f3e, 0x0}, {0xfab2, 0x8005, 0x0}, {0xfab3, 0x8352, 0x0}, {0xfab4, 0x83ef, 0x0}, {0xfab5, 0x8779, 0x0}, {0xfab6, 0x8941, 0x0}, {0xfab7, 0x8986, 0x0}, {0xfab8, 0x8996, 0x0}, {0xfab9, 0x8abf, 0x0}, {0xfaba, 0x8af8, 0x0}, {0xfabb, 0x8acb, 0x0}, {0xfabc, 0x8b01, 0x0}, {0xfabd, 0x8afe, 0x0}, {0xfabe, 0x8aed, 0x0}, {0xfabf, 0x8b39, 0x0}, {0xfac0, 0x8b8a, 0x0}, {0xfac1, 0x8d08, 0x0}, {0xfac2, 0x8f38, 0x0}, {0xfac3, 0x9072, 0x0}, {0xfac4, 0x9199, 0x0}, {0xfac5, 0x9276, 0x0}, {0xfac6, 0x967c, 0x0}, {0xfac7, 0x96e3, 0x0}, {0xfac8, 0x9756, 0x0}, {0xfac9, 0x97db, 0x0}, {0xfaca, 0x97ff, 0x0}, {0xfacb, 0x980b, 0x0}, {0xfacc, 0x983b, 0x0}, {0xfacd, 0x9b12, 0x0}, {0xface, 0x9f9c, 0x0}, {0xfacf, 0x2284a, 0x0}, {0xfad0, 0x22844, 0x0}, {0xfad1, 0x233d5, 0x0}, {0xfad2, 0x3b9d, 0x0}, {0xfad3, 0x4018, 0x0}, {0xfad4, 0x4039, 0x0}, {0xfad5, 0x25249, 0x0}, {0xfad6, 0x25cd0, 0x0}, {0xfad7, 0x27ed3, 0x0}, {0xfad8, 0x9f43, 0x0}, {0xfad9, 0x9f8e, 0x0}, {0xfb1d, 0x5d9, 0x5b4}, {0xfb1f, 0x5f2, 0x5b7}, {0xfb2a, 0x5e9, 0x5c1}, {0xfb2b, 0x5e9, 0x5c2}, {0xfb2c, 0xfb49, 0x5c1}, {0xfb2d, 0xfb49, 0x5c2}, {0xfb2e, 0x5d0, 0x5b7}, {0xfb2f, 0x5d0, 0x5b8}, {0xfb30, 0x5d0, 0x5bc}, {0xfb31, 0x5d1, 0x5bc}, {0xfb32, 0x5d2, 0x5bc}, {0xfb33, 0x5d3, 0x5bc}, {0xfb34, 0x5d4, 0x5bc}, {0xfb35, 0x5d5, 0x5bc}, {0xfb36, 0x5d6, 0x5bc}, {0xfb38, 0x5d8, 0x5bc}, {0xfb39, 0x5d9, 0x5bc}, {0xfb3a, 0x5da, 0x5bc}, {0xfb3b, 0x5db, 0x5bc}, {0xfb3c, 0x5dc, 0x5bc}, {0xfb3e, 0x5de, 0x5bc}, {0xfb40, 0x5e0, 0x5bc}, {0xfb41, 0x5e1, 0x5bc}, {0xfb43, 0x5e3, 0x5bc}, {0xfb44, 0x5e4, 0x5bc}, {0xfb46, 0x5e6, 0x5bc}, {0xfb47, 0x5e7, 0x5bc}, {0xfb48, 0x5e8, 0x5bc}, {0xfb49, 0x5e9, 0x5bc}, {0xfb4a, 0x5ea, 0x5bc}, {0xfb4b, 0x5d5, 0x5b9}, {0xfb4c, 0x5d1, 0x5bf}, {0xfb4d, 0x5db, 0x5bf}, {0xfb4e, 0x5e4, 0x5bf}, {0x105c9, 0x105d2, 0x307}, {0x105e4, 0x105da, 0x307}, {0x1109a, 0x11099, 0x110ba}, {0x1109c, 0x1109b, 0x110ba}, {0x110ab, 0x110a5, 0x110ba}, {0x1112e, 0x11131, 0x11127}, {0x1112f, 0x11132, 0x11127}, {0x1134b, 0x11347, 0x1133e}, {0x1134c, 0x11347, 0x11357}, {0x11383, 0x11382, 0x113c9}, {0x11385, 0x11384, 0x113bb}, {0x1138e, 0x1138b, 0x113c2}, {0x11391, 0x11390, 0x113c9}, {0x113c5, 0x113c2, 0x113c2}, {0x113c7, 0x113c2, 0x113b8}, {0x113c8, 0x113c2, 0x113c9}, {0x114bb, 0x114b9, 0x114ba}, {0x114bc, 0x114b9, 0x114b0}, {0x114be, 0x114b9, 0x114bd}, {0x115ba, 0x115b8, 0x115af}, {0x115bb, 0x115b9, 0x115af}, {0x11938, 0x11935, 0x11930}, {0x16121, 0x1611e, 0x1611e}, {0x16122, 0x1611e, 0x16129}, {0x16123, 0x1611e, 0x1611f}, {0x16124, 0x16129, 0x1611f}, {0x16125, 0x1611e, 0x16120}, {0x16126, 0x16121, 0x1611f}, {0x16127, 0x16122, 0x1611f}, {0x16128, 0x16121, 0x16120}, {0x16d68, 0x16d67, 0x16d67}, {0x16d69, 0x16d63, 0x16d67}, {0x16d6a, 0x16d69, 0x16d67}, {0x1d15e, 0x1d157, 0x1d165}, {0x1d15f, 0x1d158, 0x1d165}, {0x1d160, 0x1d15f, 0x1d16e}, {0x1d161, 0x1d15f, 0x1d16f}, {0x1d162, 0x1d15f, 0x1d170}, {0x1d163, 0x1d15f, 0x1d171}, {0x1d164, 0x1d15f, 0x1d172}, {0x1d1bb, 0x1d1b9, 0x1d165}, {0x1d1bc, 0x1d1ba, 0x1d165}, {0x1d1bd, 0x1d1bb, 0x1d16e}, {0x1d1be, 0x1d1bc, 0x1d16e}, {0x1d1bf, 0x1d1bb, 0x1d16f}, {0x1d1c0, 0x1d1bc, 0x1d16f}, {0x2f800, 0x4e3d, 0x0}, {0x2f801, 0x4e38, 0x0}, {0x2f802, 0x4e41, 0x0}, {0x2f803, 0x20122, 0x0}, {0x2f804, 0x4f60, 0x0}, {0x2f805, 0x4fae, 0x0}, {0x2f806, 0x4fbb, 0x0}, {0x2f807, 0x5002, 0x0}, {0x2f808, 0x507a, 0x0}, {0x2f809, 0x5099, 0x0}, {0x2f80a, 0x50e7, 0x0}, {0x2f80b, 0x50cf, 0x0}, {0x2f80c, 0x349e, 0x0}, {0x2f80d, 0x2063a, 0x0}, {0x2f80e, 0x514d, 0x0}, {0x2f80f, 0x5154, 0x0}, {0x2f810, 0x5164, 0x0}, {0x2f811, 0x5177, 0x0}, {0x2f812, 0x2051c, 0x0}, {0x2f813, 0x34b9, 0x0}, {0x2f814, 0x5167, 0x0}, {0x2f815, 0x518d, 0x0}, {0x2f816, 0x2054b, 0x0}, {0x2f817, 0x5197, 0x0}, {0x2f818, 0x51a4, 0x0}, {0x2f819, 0x4ecc, 0x0}, {0x2f81a, 0x51ac, 0x0}, {0x2f81b, 0x51b5, 0x0}, {0x2f81c, 0x291df, 0x0}, {0x2f81d, 0x51f5, 0x0}, {0x2f81e, 0x5203, 0x0}, {0x2f81f, 0x34df, 0x0}, {0x2f820, 0x523b, 0x0}, {0x2f821, 0x5246, 0x0}, {0x2f822, 0x5272, 0x0}, {0x2f823, 0x5277, 0x0}, {0x2f824, 0x3515, 0x0}, {0x2f825, 0x52c7, 0x0}, {0x2f826, 0x52c9, 0x0}, {0x2f827, 0x52e4, 0x0}, {0x2f828, 0x52fa, 0x0}, {0x2f829, 0x5305, 0x0}, {0x2f82a, 0x5306, 0x0}, {0x2f82b, 0x5317, 0x0}, {0x2f82c, 0x5349, 0x0}, {0x2f82d, 0x5351, 0x0}, {0x2f82e, 0x535a, 0x0}, {0x2f82f, 0x5373, 0x0}, {0x2f830, 0x537d, 0x0}, {0x2f831, 0x537f, 0x0}, {0x2f832, 0x537f, 0x0}, {0x2f833, 0x537f, 0x0}, {0x2f834, 0x20a2c, 0x0}, {0x2f835, 0x7070, 0x0}, {0x2f836, 0x53ca, 0x0}, {0x2f837, 0x53df, 0x0}, {0x2f838, 0x20b63, 0x0}, {0x2f839, 0x53eb, 0x0}, {0x2f83a, 0x53f1, 0x0}, {0x2f83b, 0x5406, 0x0}, {0x2f83c, 0x549e, 0x0}, {0x2f83d, 0x5438, 0x0}, {0x2f83e, 0x5448, 0x0}, {0x2f83f, 0x5468, 0x0}, {0x2f840, 0x54a2, 0x0}, {0x2f841, 0x54f6, 0x0}, {0x2f842, 0x5510, 0x0}, {0x2f843, 0x5553, 0x0}, {0x2f844, 0x5563, 0x0}, {0x2f845, 0x5584, 0x0}, {0x2f846, 0x5584, 0x0}, {0x2f847, 0x5599, 0x0}, {0x2f848, 0x55ab, 0x0}, {0x2f849, 0x55b3, 0x0}, {0x2f84a, 0x55c2, 0x0}, {0x2f84b, 0x5716, 0x0}, {0x2f84c, 0x5606, 0x0}, {0x2f84d, 0x5717, 0x0}, {0x2f84e, 0x5651, 0x0}, {0x2f84f, 0x5674, 0x0}, {0x2f850, 0x5207, 0x0}, {0x2f851, 0x58ee, 0x0}, {0x2f852, 0x57ce, 0x0}, {0x2f853, 0x57f4, 0x0}, {0x2f854, 0x580d, 0x0}, {0x2f855, 0x578b, 0x0}, {0x2f856, 0x5832, 0x0}, {0x2f857, 0x5831, 0x0}, {0x2f858, 0x58ac, 0x0}, {0x2f859, 0x214e4, 0x0}, {0x2f85a, 0x58f2, 0x0}, {0x2f85b, 0x58f7, 0x0}, {0x2f85c, 0x5906, 0x0}, {0x2f85d, 0x591a, 0x0}, {0x2f85e, 0x5922, 0x0}, {0x2f85f, 0x5962, 0x0}, {0x2f860, 0x216a8, 0x0}, {0x2f861, 0x216ea, 0x0}, {0x2f862, 0x59ec, 0x0}, {0x2f863, 0x5a1b, 0x0}, {0x2f864, 0x5a27, 0x0}, {0x2f865, 0x59d8, 0x0}, {0x2f866, 0x5a66, 0x0}, {0x2f867, 0x36ee, 0x0}, {0x2f868, 0x36fc, 0x0}, {0x2f869, 0x5b08, 0x0}, {0x2f86a, 0x5b3e, 0x0}, {0x2f86b, 0x5b3e, 0x0}, {0x2f86c, 0x219c8, 0x0}, {0x2f86d, 0x5bc3, 0x0}, {0x2f86e, 0x5bd8, 0x0}, {0x2f86f, 0x5be7, 0x0}, {0x2f870, 0x5bf3, 0x0}, {0x2f871, 0x21b18, 0x0}, {0x2f872, 0x5bff, 0x0}, {0x2f873, 0x5c06, 0x0}, {0x2f874, 0x5f53, 0x0}, {0x2f875, 0x5c22, 0x0}, {0x2f876, 0x3781, 0x0}, {0x2f877, 0x5c60, 0x0}, {0x2f878, 0x5c6e, 0x0}, {0x2f879, 0x5cc0, 0x0}, {0x2f87a, 0x5c8d, 0x0}, {0x2f87b, 0x21de4, 0x0}, {0x2f87c, 0x5d43, 0x0}, {0x2f87d, 0x21de6, 0x0}, {0x2f87e, 0x5d6e, 0x0}, {0x2f87f, 0x5d6b, 0x0}, {0x2f880, 0x5d7c, 0x0}, {0x2f881, 0x5de1, 0x0}, {0x2f882, 0x5de2, 0x0}, {0x2f883, 0x382f, 0x0}, {0x2f884, 0x5dfd, 0x0}, {0x2f885, 0x5e28, 0x0}, {0x2f886, 0x5e3d, 0x0}, {0x2f887, 0x5e69, 0x0}, {0x2f888, 0x3862, 0x0}, {0x2f889, 0x22183, 0x0}, {0x2f88a, 0x387c, 0x0}, {0x2f88b, 0x5eb0, 0x0}, {0x2f88c, 0x5eb3, 0x0}, {0x2f88d, 0x5eb6, 0x0}, {0x2f88e, 0x5eca, 0x0}, {0x2f88f, 0x2a392, 0x0}, {0x2f890, 0x5efe, 0x0}, {0x2f891, 0x22331, 0x0}, {0x2f892, 0x22331, 0x0}, {0x2f893, 0x8201, 0x0}, {0x2f894, 0x5f22, 0x0}, {0x2f895, 0x5f22, 0x0}, {0x2f896, 0x38c7, 0x0}, {0x2f897, 0x232b8, 0x0}, {0x2f898, 0x261da, 0x0}, {0x2f899, 0x5f62, 0x0}, {0x2f89a, 0x5f6b, 0x0}, {0x2f89b, 0x38e3, 0x0}, {0x2f89c, 0x5f9a, 0x0}, {0x2f89d, 0x5fcd, 0x0}, {0x2f89e, 0x5fd7, 0x0}, {0x2f89f, 0x5ff9, 0x0}, {0x2f8a0, 0x6081, 0x0}, {0x2f8a1, 0x393a, 0x0}, {0x2f8a2, 0x391c, 0x0}, {0x2f8a3, 0x6094, 0x0}, {0x2f8a4, 0x226d4, 0x0}, {0x2f8a5, 0x60c7, 0x0}, {0x2f8a6, 0x6148, 0x0}, {0x2f8a7, 0x614c, 0x0}, {0x2f8a8, 0x614e, 0x0}, {0x2f8a9, 0x614c, 0x0}, {0x2f8aa, 0x617a, 0x0}, {0x2f8ab, 0x618e, 0x0}, {0x2f8ac, 0x61b2, 0x0}, {0x2f8ad, 0x61a4, 0x0}, {0x2f8ae, 0x61af, 0x0}, {0x2f8af, 0x61de, 0x0}, {0x2f8b0, 0x61f2, 0x0}, {0x2f8b1, 0x61f6, 0x0}, {0x2f8b2, 0x6210, 0x0}, {0x2f8b3, 0x621b, 0x0}, {0x2f8b4, 0x625d, 0x0}, {0x2f8b5, 0x62b1, 0x0}, {0x2f8b6, 0x62d4, 0x0}, {0x2f8b7, 0x6350, 0x0}, {0x2f8b8, 0x22b0c, 0x0}, {0x2f8b9, 0x633d, 0x0}, {0x2f8ba, 0x62fc, 0x0}, {0x2f8bb, 0x6368, 0x0}, {0x2f8bc, 0x6383, 0x0}, {0x2f8bd, 0x63e4, 0x0}, {0x2f8be, 0x22bf1, 0x0}, {0x2f8bf, 0x6422, 0x0}, {0x2f8c0, 0x63c5, 0x0}, {0x2f8c1, 0x63a9, 0x0}, {0x2f8c2, 0x3a2e, 0x0}, {0x2f8c3, 0x6469, 0x0}, {0x2f8c4, 0x647e, 0x0}, {0x2f8c5, 0x649d, 0x0}, {0x2f8c6, 0x6477, 0x0}, {0x2f8c7, 0x3a6c, 0x0}, {0x2f8c8, 0x654f, 0x0}, {0x2f8c9, 0x656c, 0x0}, {0x2f8ca, 0x2300a, 0x0}, {0x2f8cb, 0x65e3, 0x0}, {0x2f8cc, 0x66f8, 0x0}, {0x2f8cd, 0x6649, 0x0}, {0x2f8ce, 0x3b19, 0x0}, {0x2f8cf, 0x6691, 0x0}, {0x2f8d0, 0x3b08, 0x0}, {0x2f8d1, 0x3ae4, 0x0}, {0x2f8d2, 0x5192, 0x0}, {0x2f8d3, 0x5195, 0x0}, {0x2f8d4, 0x6700, 0x0}, {0x2f8d5, 0x669c, 0x0}, {0x2f8d6, 0x80ad, 0x0}, {0x2f8d7, 0x43d9, 0x0}, {0x2f8d8, 0x6717, 0x0}, {0x2f8d9, 0x671b, 0x0}, {0x2f8da, 0x6721, 0x0}, {0x2f8db, 0x675e, 0x0}, {0x2f8dc, 0x6753, 0x0}, {0x2f8dd, 0x233c3, 0x0}, {0x2f8de, 0x3b49, 0x0}, {0x2f8df, 0x67fa, 0x0}, {0x2f8e0, 0x6785, 0x0}, {0x2f8e1, 0x6852, 0x0}, {0x2f8e2, 0x6885, 0x0}, {0x2f8e3, 0x2346d, 0x0}, {0x2f8e4, 0x688e, 0x0}, {0x2f8e5, 0x681f, 0x0}, {0x2f8e6, 0x6914, 0x0}, {0x2f8e7, 0x3b9d, 0x0}, {0x2f8e8, 0x6942, 0x0}, {0x2f8e9, 0x69a3, 0x0}, {0x2f8ea, 0x69ea, 0x0}, {0x2f8eb, 0x6aa8, 0x0}, {0x2f8ec, 0x236a3, 0x0}, {0x2f8ed, 0x6adb, 0x0}, {0x2f8ee, 0x3c18, 0x0}, {0x2f8ef, 0x6b21, 0x0}, {0x2f8f0, 0x238a7, 0x0}, {0x2f8f1, 0x6b54, 0x0}, {0x2f8f2, 0x3c4e, 0x0}, {0x2f8f3, 0x6b72, 0x0}, {0x2f8f4, 0x6b9f, 0x0}, {0x2f8f5, 0x6bba, 0x0}, {0x2f8f6, 0x6bbb, 0x0}, {0x2f8f7, 0x23a8d, 0x0}, {0x2f8f8, 0x21d0b, 0x0}, {0x2f8f9, 0x23afa, 0x0}, {0x2f8fa, 0x6c4e, 0x0}, {0x2f8fb, 0x23cbc, 0x0}, {0x2f8fc, 0x6cbf, 0x0}, {0x2f8fd, 0x6ccd, 0x0}, {0x2f8fe, 0x6c67, 0x0}, {0x2f8ff, 0x6d16, 0x0}, {0x2f900, 0x6d3e, 0x0}, {0x2f901, 0x6d77, 0x0}, {0x2f902, 0x6d41, 0x0}, {0x2f903, 0x6d69, 0x0}, {0x2f904, 0x6d78, 0x0}, {0x2f905, 0x6d85, 0x0}, {0x2f906, 0x23d1e, 0x0}, {0x2f907, 0x6d34, 0x0}, {0x2f908, 0x6e2f, 0x0}, {0x2f909, 0x6e6e, 0x0}, {0x2f90a, 0x3d33, 0x0}, {0x2f90b, 0x6ecb, 0x0}, {0x2f90c, 0x6ec7, 0x0}, {0x2f90d, 0x23ed1, 0x0}, {0x2f90e, 0x6df9, 0x0}, {0x2f90f, 0x6f6e, 0x0}, {0x2f910, 0x23f5e, 0x0}, {0x2f911, 0x23f8e, 0x0}, {0x2f912, 0x6fc6, 0x0}, {0x2f913, 0x7039, 0x0}, {0x2f914, 0x701e, 0x0}, {0x2f915, 0x701b, 0x0}, {0x2f916, 0x3d96, 0x0}, {0x2f917, 0x704a, 0x0}, {0x2f918, 0x707d, 0x0}, {0x2f919, 0x7077, 0x0}, {0x2f91a, 0x70ad, 0x0}, {0x2f91b, 0x20525, 0x0}, {0x2f91c, 0x7145, 0x0}, {0x2f91d, 0x24263, 0x0}, {0x2f91e, 0x719c, 0x0}, {0x2f91f, 0x243ab, 0x0}, {0x2f920, 0x7228, 0x0}, {0x2f921, 0x7235, 0x0}, {0x2f922, 0x7250, 0x0}, {0x2f923, 0x24608, 0x0}, {0x2f924, 0x7280, 0x0}, {0x2f925, 0x7295, 0x0}, {0x2f926, 0x24735, 0x0}, {0x2f927, 0x24814, 0x0}, {0x2f928, 0x737a, 0x0}, {0x2f929, 0x738b, 0x0}, {0x2f92a, 0x3eac, 0x0}, {0x2f92b, 0x73a5, 0x0}, {0x2f92c, 0x3eb8, 0x0}, {0x2f92d, 0x3eb8, 0x0}, {0x2f92e, 0x7447, 0x0}, {0x2f92f, 0x745c, 0x0}, {0x2f930, 0x7471, 0x0}, {0x2f931, 0x7485, 0x0}, {0x2f932, 0x74ca, 0x0}, {0x2f933, 0x3f1b, 0x0}, {0x2f934, 0x7524, 0x0}, {0x2f935, 0x24c36, 0x0}, {0x2f936, 0x753e, 0x0}, {0x2f937, 0x24c92, 0x0}, {0x2f938, 0x7570, 0x0}, {0x2f939, 0x2219f, 0x0}, {0x2f93a, 0x7610, 0x0}, {0x2f93b, 0x24fa1, 0x0}, {0x2f93c, 0x24fb8, 0x0}, {0x2f93d, 0x25044, 0x0}, {0x2f93e, 0x3ffc, 0x0}, {0x2f93f, 0x4008, 0x0}, {0x2f940, 0x76f4, 0x0}, {0x2f941, 0x250f3, 0x0}, {0x2f942, 0x250f2, 0x0}, {0x2f943, 0x25119, 0x0}, {0x2f944, 0x25133, 0x0}, {0x2f945, 0x771e, 0x0}, {0x2f946, 0x771f, 0x0}, {0x2f947, 0x771f, 0x0}, {0x2f948, 0x774a, 0x0}, {0x2f949, 0x4039, 0x0}, {0x2f94a, 0x778b, 0x0}, {0x2f94b, 0x4046, 0x0}, {0x2f94c, 0x4096, 0x0}, {0x2f94d, 0x2541d, 0x0}, {0x2f94e, 0x784e, 0x0}, {0x2f94f, 0x788c, 0x0}, {0x2f950, 0x78cc, 0x0}, {0x2f951, 0x40e3, 0x0}, {0x2f952, 0x25626, 0x0}, {0x2f953, 0x7956, 0x0}, {0x2f954, 0x2569a, 0x0}, {0x2f955, 0x256c5, 0x0}, {0x2f956, 0x798f, 0x0}, {0x2f957, 0x79eb, 0x0}, {0x2f958, 0x412f, 0x0}, {0x2f959, 0x7a40, 0x0}, {0x2f95a, 0x7a4a, 0x0}, {0x2f95b, 0x7a4f, 0x0}, {0x2f95c, 0x2597c, 0x0}, {0x2f95d, 0x25aa7, 0x0}, {0x2f95e, 0x25aa7, 0x0}, {0x2f95f, 0x7aee, 0x0}, {0x2f960, 0x4202, 0x0}, {0x2f961, 0x25bab, 0x0}, {0x2f962, 0x7bc6, 0x0}, {0x2f963, 0x7bc9, 0x0}, {0x2f964, 0x4227, 0x0}, {0x2f965, 0x25c80, 0x0}, {0x2f966, 0x7cd2, 0x0}, {0x2f967, 0x42a0, 0x0}, {0x2f968, 0x7ce8, 0x0}, {0x2f969, 0x7ce3, 0x0}, {0x2f96a, 0x7d00, 0x0}, {0x2f96b, 0x25f86, 0x0}, {0x2f96c, 0x7d63, 0x0}, {0x2f96d, 0x4301, 0x0}, {0x2f96e, 0x7dc7, 0x0}, {0x2f96f, 0x7e02, 0x0}, {0x2f970, 0x7e45, 0x0}, {0x2f971, 0x4334, 0x0}, {0x2f972, 0x26228, 0x0}, {0x2f973, 0x26247, 0x0}, {0x2f974, 0x4359, 0x0}, {0x2f975, 0x262d9, 0x0}, {0x2f976, 0x7f7a, 0x0}, {0x2f977, 0x2633e, 0x0}, {0x2f978, 0x7f95, 0x0}, {0x2f979, 0x7ffa, 0x0}, {0x2f97a, 0x8005, 0x0}, {0x2f97b, 0x264da, 0x0}, {0x2f97c, 0x26523, 0x0}, {0x2f97d, 0x8060, 0x0}, {0x2f97e, 0x265a8, 0x0}, {0x2f97f, 0x8070, 0x0}, {0x2f980, 0x2335f, 0x0}, {0x2f981, 0x43d5, 0x0}, {0x2f982, 0x80b2, 0x0}, {0x2f983, 0x8103, 0x0}, {0x2f984, 0x440b, 0x0}, {0x2f985, 0x813e, 0x0}, {0x2f986, 0x5ab5, 0x0}, {0x2f987, 0x267a7, 0x0}, {0x2f988, 0x267b5, 0x0}, {0x2f989, 0x23393, 0x0}, {0x2f98a, 0x2339c, 0x0}, {0x2f98b, 0x8201, 0x0}, {0x2f98c, 0x8204, 0x0}, {0x2f98d, 0x8f9e, 0x0}, {0x2f98e, 0x446b, 0x0}, {0x2f98f, 0x8291, 0x0}, {0x2f990, 0x828b, 0x0}, {0x2f991, 0x829d, 0x0}, {0x2f992, 0x52b3, 0x0}, {0x2f993, 0x82b1, 0x0}, {0x2f994, 0x82b3, 0x0}, {0x2f995, 0x82bd, 0x0}, {0x2f996, 0x82e6, 0x0}, {0x2f997, 0x26b3c, 0x0}, {0x2f998, 0x82e5, 0x0}, {0x2f999, 0x831d, 0x0}, {0x2f99a, 0x8363, 0x0}, {0x2f99b, 0x83ad, 0x0}, {0x2f99c, 0x8323, 0x0}, {0x2f99d, 0x83bd, 0x0}, {0x2f99e, 0x83e7, 0x0}, {0x2f99f, 0x8457, 0x0}, {0x2f9a0, 0x8353, 0x0}, {0x2f9a1, 0x83ca, 0x0}, {0x2f9a2, 0x83cc, 0x0}, {0x2f9a3, 0x83dc, 0x0}, {0x2f9a4, 0x26c36, 0x0}, {0x2f9a5, 0x26d6b, 0x0}, {0x2f9a6, 0x26cd5, 0x0}, {0x2f9a7, 0x452b, 0x0}, {0x2f9a8, 0x84f1, 0x0}, {0x2f9a9, 0x84f3, 0x0}, {0x2f9aa, 0x8516, 0x0}, {0x2f9ab, 0x273ca, 0x0}, {0x2f9ac, 0x8564, 0x0}, {0x2f9ad, 0x26f2c, 0x0}, {0x2f9ae, 0x455d, 0x0}, {0x2f9af, 0x4561, 0x0}, {0x2f9b0, 0x26fb1, 0x0}, {0x2f9b1, 0x270d2, 0x0}, {0x2f9b2, 0x456b, 0x0}, {0x2f9b3, 0x8650, 0x0}, {0x2f9b4, 0x865c, 0x0}, {0x2f9b5, 0x8667, 0x0}, {0x2f9b6, 0x8669, 0x0}, {0x2f9b7, 0x86a9, 0x0}, {0x2f9b8, 0x8688, 0x0}, {0x2f9b9, 0x870e, 0x0}, {0x2f9ba, 0x86e2, 0x0}, {0x2f9bb, 0x8779, 0x0}, {0x2f9bc, 0x8728, 0x0}, {0x2f9bd, 0x876b, 0x0}, {0x2f9be, 0x8786, 0x0}, {0x2f9bf, 0x45d7, 0x0}, {0x2f9c0, 0x87e1, 0x0}, {0x2f9c1, 0x8801, 0x0}, {0x2f9c2, 0x45f9, 0x0}, {0x2f9c3, 0x8860, 0x0}, {0x2f9c4, 0x8863, 0x0}, {0x2f9c5, 0x27667, 0x0}, {0x2f9c6, 0x88d7, 0x0}, {0x2f9c7, 0x88de, 0x0}, {0x2f9c8, 0x4635, 0x0}, {0x2f9c9, 0x88fa, 0x0}, {0x2f9ca, 0x34bb, 0x0}, {0x2f9cb, 0x278ae, 0x0}, {0x2f9cc, 0x27966, 0x0}, {0x2f9cd, 0x46be, 0x0}, {0x2f9ce, 0x46c7, 0x0}, {0x2f9cf, 0x8aa0, 0x0}, {0x2f9d0, 0x8aed, 0x0}, {0x2f9d1, 0x8b8a, 0x0}, {0x2f9d2, 0x8c55, 0x0}, {0x2f9d3, 0x27ca8, 0x0}, {0x2f9d4, 0x8cab, 0x0}, {0x2f9d5, 0x8cc1, 0x0}, {0x2f9d6, 0x8d1b, 0x0}, {0x2f9d7, 0x8d77, 0x0}, {0x2f9d8, 0x27f2f, 0x0}, {0x2f9d9, 0x20804, 0x0}, {0x2f9da, 0x8dcb, 0x0}, {0x2f9db, 0x8dbc, 0x0}, {0x2f9dc, 0x8df0, 0x0}, {0x2f9dd, 0x208de, 0x0}, {0x2f9de, 0x8ed4, 0x0}, {0x2f9df, 0x8f38, 0x0}, {0x2f9e0, 0x285d2, 0x0}, {0x2f9e1, 0x285ed, 0x0}, {0x2f9e2, 0x9094, 0x0}, {0x2f9e3, 0x90f1, 0x0}, {0x2f9e4, 0x9111, 0x0}, {0x2f9e5, 0x2872e, 0x0}, {0x2f9e6, 0x911b, 0x0}, {0x2f9e7, 0x9238, 0x0}, {0x2f9e8, 0x92d7, 0x0}, {0x2f9e9, 0x92d8, 0x0}, {0x2f9ea, 0x927c, 0x0}, {0x2f9eb, 0x93f9, 0x0}, {0x2f9ec, 0x9415, 0x0}, {0x2f9ed, 0x28bfa, 0x0}, {0x2f9ee, 0x958b, 0x0}, {0x2f9ef, 0x4995, 0x0}, {0x2f9f0, 0x95b7, 0x0}, {0x2f9f1, 0x28d77, 0x0}, {0x2f9f2, 0x49e6, 0x0}, {0x2f9f3, 0x96c3, 0x0}, {0x2f9f4, 0x5db2, 0x0}, {0x2f9f5, 0x9723, 0x0}, {0x2f9f6, 0x29145, 0x0}, {0x2f9f7, 0x2921a, 0x0}, {0x2f9f8, 0x4a6e, 0x0}, {0x2f9f9, 0x4a76, 0x0}, {0x2f9fa, 0x97e0, 0x0}, {0x2f9fb, 0x2940a, 0x0}, {0x2f9fc, 0x4ab2, 0x0}, {0x2f9fd, 0x29496, 0x0}, {0x2f9fe, 0x980b, 0x0}, {0x2f9ff, 0x980b, 0x0}, {0x2fa00, 0x9829, 0x0}, {0x2fa01, 0x295b6, 0x0}, {0x2fa02, 0x98e2, 0x0}, {0x2fa03, 0x4b33, 0x0}, {0x2fa04, 0x9929, 0x0}, {0x2fa05, 0x99a7, 0x0}, {0x2fa06, 0x99c2, 0x0}, {0x2fa07, 0x99fe, 0x0}, {0x2fa08, 0x4bce, 0x0}, {0x2fa09, 0x29b30, 0x0}, {0x2fa0a, 0x9b12, 0x0}, {0x2fa0b, 0x9c40, 0x0}, {0x2fa0c, 0x9cfd, 0x0}, {0x2fa0d, 0x4cce, 0x0}, {0x2fa0e, 0x4ced, 0x0}, {0x2fa0f, 0x9d67, 0x0}, {0x2fa10, 0x2a0ce, 0x0}, {0x2fa11, 0x4cf8, 0x0}, {0x2fa12, 0x2a105, 0x0}, {0x2fa13, 0x2a20e, 0x0}, {0x2fa14, 0x2a291, 0x0}, {0x2fa15, 0x9ebb, 0x0}, {0x2fa16, 0x4d56, 0x0}, {0x2fa17, 0x9ef9, 0x0}, {0x2fa18, 0x9efe, 0x0}, {0x2fa19, 0x9f05, 0x0}, {0x2fa1a, 0x9f0f, 0x0}, {0x2fa1b, 0x9f16, 0x0}, {0x2fa1c, 0x9f3b, 0x0}, {0x2fa1d, 0x2a600, 0x0}, };
    struct Composition {
        uint32_t first, second, code;
    };
    constexpr Composition compositions[] = { {0x3c, 0x338, 0x226e}, {0x3d, 0x338, 0x2260}, {0x3e, 0x338, 0x226f}, {0x41, 0x300, 0xc0}, {0x41, 0x301, 0xc1}, {0x41, 0x302, 0xc2}, {0x41, 0x303, 0xc3}, {0x41, 0x304, 0x100}, {0x41, 0x306, 0x102}, {0x41, 0x307, 0x226}, {0x41, 0x308, 0xc4}, {0x41, 0x309, 0x1ea2}, {0x41, 0x30a, 0xc5}, {0x41, 0x30c, 0x1cd}, {0x41, 0x30f, 0x200}, {0x41, 0x311, 0x202}, {0x41, 0x323, 0x1ea0}, {0x41, 0x325, 0x1e00}, {0x41, 0x328, 0x104}, {0x42, 0x307, 0x1e02}, {0x42, 0x323, 0x1e04}, {0x42, 0x331, 0x1e06}, {0x43, 0x301, 0x106}, {0x43, 0x302, 0x108}, {0x43, 0x307, 0x10a}, {0x43, 0x30c, 0x10c}, {0x43, 0x327, 0xc7}, {0x44, 0x307, 0x1e0a}, {0x44, 0x30c, 0x10e}, {0x44, 0x323, 0x1e0c}, {0x44, 0x327, 0x1e10}, {0x44, 0x32d, 0x1e12}, {0x44, 0x331, 0x1e0e}, {0x45, 0x300, 0xc8}, {0x45, 0x301, 0xc9}, {0x45, 0x302, 0xca}, {0x45, 0x303, 0x1ebc}, {0x45, 0x304, 0x112}, {0x45, 0x306, 0x114}, {0x45, 0x307, 0x116}, {0x45, 0x308, 0xcb}, {0x45, 0x309, 0x1eba}, {0x45, 0x30c, 0x11a}, {0x45, 0x30f, 0x204}, {0x45, 0x311, 0x206}, {0x45, 0x323, 0x1eb8}, {0x45, 0x327, 0x228}, {0x45, 0x328, 0x118}, {0x45, 0x32d, 0x1e18}, {0x45, 0x330, 0x1e1a}, {0x46, 0x307, 0x1e1e}, {0x47, 0x301, 0x1f4}, {0x47, 0x302, 0x11c}, {0x47, 0x304, 0x1e20}, {0x47, 0x306, 0x11e}, {0x47, 0x307, 0x120}, {0x47, 0x30c, 0x1e6}, {0x47, 0x327, 0x122}, {0x48, 0x302, 0x124}, {0x48, 0x307, 0x1e22}, {0x48, 0x308, 0x1e26}, {0x48, 0x30c, 0x21e}, {0x48, 0x323, 0x1e24}, {0x48, 0x327, 0x1e28}, {0x48, 0x32e, 0x1e2a}, {0x49, 0x300, 0xcc}, {0x49, 0x301, 0xcd}, {0x49, 0x302, 0xce}, {0x49, 0x303, 0x128}, {0x49, 0x304, 0x12a}, {0x49, 0x306, 0x12c}, {0x49, 0x307, 0x130}, {0x49, 0x308, 0xcf}, {0x49, 0x309, 0x1ec8}, {0x49, 0x30c, 0x1cf}, {0x49, 0x30f, 0x208}, {0x49, 0x311, 0x20a}, {0x49, 0x323, 0x1eca}, {0x49, 0x328, 0x12e}, {0x49, 0x330, 0x1e2c}, {0x4a, 0x302, 0x134}, {0x4b, 0x301, 0x1e30}, {0x4b, 0x30c, 0x1e8}, {0x4b, 0x323, 0x1e32}, {0x4b, 0x327, 0x136}, {0x4b, 0x331, 0x1e34}, {0x4c, 0x301, 0x139}, {0x4c, 0x30c, 0x13d}, {0x4c, 0x323, 0x1e36}, {0x4c, 0x327, 0x13b}, {0x4c, 0x32d, 0x1e3c}, {0x4c, 0x331, 0x1e3a}, {0x4d, 0x301, 0x1e3e}, {0x4d, 0x307, 0x1e40}, {0x4d, 0x323, 0x1e42}, {0x4e, 0x300, 0x1f8}, {0x4e, 0x301, 0x143}, {0x4e, 0x303, 0xd1}, {0x4e, 0x307, 0x1e44}, {0x4e, 0x30c, 0x147}, {0x4e, 0x323, 0x1e46}, {0x4e, 0x327, 0x145}, {0x4e, 0x32d, 0x1e4a}, {0x4e, 0x331, 0x1e48}, {0x4f, 0x300, 0xd2}, {0x4f, 0x301, 0xd3}, {0x4f, 0x302, 0xd4}, {0x4f, 0x303, 0xd5}, {0x4f, 0x304, 0x14c}, {0x4f, 0x306, 0x14e}, {0x4f, 0x307, 0x22e}, {0x4f, 0x308, 0xd6}, {0x4f, 0x309, 0x1ece}, {0x4f, 0x30b, 0x150}, {0x4f, 0x30c, 0x1d1}, {0x4f, 0x30f, 0x20c}, {0x4f, 0x311, 0x20e}, {0x4f, 0x31b, 0x1a0}, {0x4f, 0x323, 0x1ecc}, {0x4f, 0x328, 0x1ea}, {0x50, 0x301, 0x1e54}, {0x50, 0x307, 0x1e56}, {0x52, 0x301, 0x154}, {0x52, 0x307, 0x1e58}, {0x52, 0x30c, 0x158}, {0x52, 0x30f, 0x210}, {0x52, 0x311, 0x212}, {0x52, 0x323, 0x1e5a}, {0x52, 0x327, 0x156}, {0x52, 0x331, 0x1e5e}, {0x53, 0x301, 0x15a}, {0x53, 0x302, 0x15c}, {0x53, 0x307, 0x1e60}, {0x53, 0x30c, 0x160}, {0x53, 0x323, 0x1e62}, {0x53, 0x326, 0x218}, {0x53, 0x327, 0x15e}, {0x54, 0x307, 0x1e6a}, {0x54, 0x30c, 0x164}, {0x54, 0x323, 0x1e6c}, {0x54, 0x326, 0x21a}, {0x54, 0x327, 0x162}, {0x54, 0x32d, 0x1e70}, {0x54, 0x331, 0x1e6e}, {0x55, 0x300, 0xd9}, {0x55, 0x301, 0xda}, {0x55, 0x302, 0xdb}, {0x55, 0x303, 0x168}, {0x55, 0x304, 0x16a}, {0x55, 0x306, 0x16c}, {0x55, 0x308, 0xdc}, {0x55, 0x309, 0x1ee6}, {0x55, 0x30a, 0x16e}, {0x55, 0x30b, 0x170}, {0x55, 0x30c, 0x1d3}, {0x55, 0x30f, 0x214}, {0x55, 0x311, 0x216}, {0x55, 0x31b, 0x1af}, {0x55, 0x323, 0x1ee4}, {0x55, 0x324, 0x1e72}, {0x55, 0x328, 0x172}, {0x55, 0x32d, 0x1e76}, {0x55, 0x330, 0x1e74}, {0x56, 0x303, 0x1e7c}, {0x56, 0x323, 0x1e7e}, {0x57, 0x300, 0x1e80}, {0x57, 0x301, 0x1e82}, {0x57, 0x302, 0x174}, {0x57, 0x307, 0x1e86}, {0x57, 0x308, 0x1e84}, {0x57, 0x323, 0x1e88}, {0x58, 0x307, 0x1e8a}, {0x58, 0x308, 0x1e8c}, {0x59, 0x300, 0x1ef2}, {0x59, 0x301, 0xdd}, {0x59, 0x302, 0x176}, {0x59, 0x303, 0x1ef8}, {0x59, 0x304, 0x232}, {0x59, 0x307, 0x1e8e}, {0x59, 0x308, 0x178}, {0x59, 0x309, 0x1ef6}, {0x59, 0x323, 0x1ef4}, {0x5a, 0x301, 0x179}, {0x5a, 0x302, 0x1e90}, {0x5a, 0x307, 0x17b}, {0x5a, 0x30c, 0x17d}, {0x5a, 0x323, 0x1e92}, {0x5a, 0x331, 0x1e94}, {0x61, 0x300, 0xe0}, {0x61, 0x301, 0xe1}, {0x61, 0x302, 0xe2}, {0x61, 0x303, 0xe3}, {0x61, 0x304, 0x101}, {0x61, 0x306, 0x103}, {0x61, 0x307, 0x227}, {0x61, 0x308, 0xe4}, {0x61, 0x309, 0x1ea3}, {0x61, 0x30a, 0xe5}, {0x61, 0x30c, 0x1ce}, {0x61, 0x30f, 0x201}, {0x61, 0x311, 0x203}, {0x61, 0x323, 0x1ea1}, {0x61, 0x325, 0x1e01}, {0x61, 0x328, 0x105}, {0x62, 0x307, 0x1e03}, {0x62, 0x323, 0x1e05}, {0x62, 0x331, 0x1e07}, {0x63, 0x301, 0x107}, {0x63, 0x302, 0x109}, {0x63, 0x307, 0x10b}, {0x63, 0x30c, 0x10d}, {0x63, 0x327, 0xe7}, {0x64, 0x307, 0x1e0b}, {0x64, 0x30c, 0x10f}, {0x64, 0x323, 0x1e0d}, {0x64, 0x327, 0x1e11}, {0x64, 0x32d, 0x1e13}, {0x64, 0x331, 0x1e0f}, {0x65, 0x300, 0xe8}, {0x65, 0x301, 0xe9}, {0x65, 0x302, 0xea}, {0x65, 0x303, 0x1ebd}, {0x65, 0x304, 0x113}, {0x65, 0x306, 0x115}, {0x65, 0x307, 0x117}, {0x65, 0x308, 0xeb}, {0x65, 0x309, 0x1ebb}, {0x65, 0x30c, 0x11b}, {0x65, 0x30f, 0x205}, {0x65, 0x311, 0x207}, {0x65, 0x323, 0x1eb9}, {0x65, 0x327, 0x229}, {0x65, 0x328, 0x119}, {0x65, 0x32d, 0x1e19}, {0x65, 0x330, 0x1e1b}, {0x66, 0x307, 0x1e1f}, {0x67, 0x301, 0x1f5}, {0x67, 0x302, 0x11d}, {0x67, 0x304, 0x1e21}, {0x67, 0x306, 0x11f}, {0x67, 0x307, 0x121}, {0x67, 0x30c, 0x1e7}, {0x67, 0x327, 0x123}, {0x68, 0x302, 0x125}, {0x68, 0x307, 0x1e23}, {0x68, 0x308, 0x1e27}, {0x68, 0x30c, 0x21f}, {0x68, 0x323, 0x1e25}, {0x68, 0x327, 0x1e29}, {0x68, 0x32e, 0x1e2b}, {0x68, 0x331, 0x1e96}, {0x69, 0x300, 0xec}, {0x69, 0x301, 0xed}, {0x69, 0x302, 0xee}, {0x69, 0x303, 0x129}, {0x69, 0x304, 0x12b}, {0x69, 0x306, 0x12d}, {0x69, 0x308, 0xef}, {0x69, 0x309, 0x1ec9}, {0x69, 0x30c, 0x1d0}, {0x69, 0x30f, 0x209}, {0x69, 0x311, 0x20b}, {0x69, 0x323, 0x1ecb}, {0x69, 0x328, 0x12f}, {0x69, 0x330, 0x1e2d}, {0x6a, 0x302, 0x135}, {0x6a, 0x30c, 0x1f0}, {0x6b, 0x301, 0x1e31}, {0x6b, 0x30c, 0x1e9}, {0x6b, 0x323, 0x1e33}, {0x6b, 0x327, 0x137}, {0x6b, 0x331, 0x1e35}, {0x6c, 0x301, 0x13a}, {0x6c, 0x30c, 0x13e}, {0x6c, 0x323, 0x1e37}, {0x6c, 0x327, 0x13c}, {0x6c, 0x32d, 0x1e3d}, {0x6c, 0x331, 0x1e3b}, {0x6d, 0x301, 0x1e3f}, {0x6d, 0x307, 0x1e41}, {0x6d, 0x323, 0x1e43}, {0x6e, 0x300, 0x1f9}, {0x6e, 0x301, 0x144}, {0x6e, 0x303, 0xf1}, {0x6e, 0x307, 0x1e45}, {0x6e, 0x30c, 0x148}, {0x6e, 0x323, 0x1e47}, {0x6e, 0x327, 0x146}, {0x6e, 0x32d, 0x1e4b}, {0x6e, 0x331, 0x1e49}, {0x6f, 0x300, 0xf2}, {0x6f, 0x301, 0xf3}, {0x6f, 0x302, 0xf4}, {0x6f, 0x303, 0xf5}, {0x6f, 0x304, 0x14d}, {0x6f, 0x306, 0x14f}, {0x6f, 0x307, 0x22f}, {0x6f, 0x308, 0xf6}, {0x6f, 0x309, 0x1ecf}, {0x6f, 0x30b, 0x151}, {0x6f, 0x30c, 0x1d2}, {0x6f, 0x30f, 0x20d}, {0x6f, 0x311, 0x20f}, {0x6f, 0x31b, 0x1a1}, {0x6f, 0x323, 0x1ecd}, {0x6f, 0x328, 0x1eb}, {0x70, 0x301, 0x1e55}, {0x70, 0x307, 0x1e57}, {0x72, 0x301, 0x155}, {0x72, 0x307, 0x1e59}, {0x72, 0x30c, 0x159}, {0x72, 0x30f, 0x211}, {0x72, 0x311, 0x213}, {0x72, 0x323, 0x1e5b}, {0x72, 0x327, 0x157}, {0x72, 0x331, 0x1e5f}, {0x73, 0x301, 0x15b}, {0x73, 0x302, 0x15d}, {0x73, 0x307, 0x1e61}, {0x73, 0x30c, 0x161}, {0x73, 0x323, 0x1e63}, {0x73, 0x326, 0x219}, {0x73, 0x327, 0x15f}, {0x74, 0x307, 0x1e6b}, {0x74, 0x308, 0x1e97}, {0x74, 0x30c, 0x165}, {0x74, 0x323, 0x1e6d}, {0x74, 0x326, 0x21b}, {0x74, 0x327, 0x163}, {0x74, 0x32d, 0x1e71}, {0x74, 0x331, 0x1e6f}, {0x75, 0x300, 0xf9}, {0x75, 0x301, 0xfa}, {0x75, 0x302, 0xfb}, {0x75, 0x303, 0x169}, {0x75, 0x304, 0x16b}, {0x75, 0x306, 0x16d}, {0x75, 0x308, 0xfc}, {0x75, 0x309, 0x1ee7}, {0x75, 0x30a, 0x16f}, {0x75, 0x30b, 0x171}, {0x75, 0x30c, 0x1d4}, {0x75, 0x30f, 0x215}, {0x75, 0x311, 0x217}, {0x75, 0x31b, 0x1b0}, {0x75, 0x323, 0x1ee5}, {0x75, 0x324, 0x1e73}, {0x75, 0x328, 0x173}, {0x75, 0x32d, 0x1e77}, {0x75, 0x330, 0x1e75}, {0x76, 0x303, 0x1e7d}, {0x76, 0x323, 0x1e7f}, {0x77, 0x300, 0x1e81}, {0x77, 0x301, 0x1e83}, {0x77, 0x302, 0x175}, {0x77, 0x307, 0x1e87}, {0x77, 0x308, 0x1e85}, {0x77, 0x30a, 0x1e98}, {0x77, 0x323, 0x1e89}, {0x78, 0x307, 0x1e8b}, {0x78, 0x308, 0x1e8d}, {0x79, 0x300, 0x1ef3}, {0x79, 0x301, 0xfd}, {0x79, 0x302, 0x177}, {0x79, 0x303, 0x1ef9}, {0x79, 0x304, 0x233}, {0x79, 0x307, 0x1e8f}, {0x79, 0x308, 0xff}, {0x79, 0x309, 0x1ef7}, {0x79, 0x30a, 0x1e99}, {0x79, 0x323, 0x1ef5}, {0x7a, 0x301, 0x17a}, {0x7a, 0x302, 0x1e91}, {0x7a, 0x307, 0x17c}, {0x7a, 0x30c, 0x17e}, {0x7a, 0x323, 0x1e93}, {0x7a, 0x331, 0x1e95}, {0xa8, 0x300, 0x1fed}, {0xa8, 0x301, 0x385}, {0xa8, 0x342, 0x1fc1}, {0xc2, 0x300, 0x1ea6}, {0xc2, 0x301, 0x1ea4}, {0xc2, 0x303, 0x1eaa}, {0xc2, 0x309, 0x1ea8}, {0xc4, 0x304, 0x1de}, {0xc5, 0x301, 0x1fa}, {0xc6, 0x301, 0x1fc}, {0xc6, 0x304, 0x1e2}, {0xc7, 0x301, 0x1e08}, {0xca, 0x300, 0x1ec0}, {0xca, 0x301, 0x1ebe}, {0xca, 0x303, 0x1ec4}, {0xca, 0x309, 0x1ec2}, {0xcf, 0x301, 0x1e2e}, {0xd4, 0x300, 0x1ed2}, {0xd4, 0x301, 0x1ed0}, {0xd4, 0x303, 0x1ed6}, {0xd4, 0x309, 0x1ed4}, {0xd5, 0x301, 0x1e4c}, {0xd5, 0x304, 0x22c}, {0xd5, 0x308, 0x1e4e}, {0xd6, 0x304, 0x22a}, {0xd8, 0x301, 0x1fe}, {0xdc, 0x300, 0x1db}, {0xdc, 0x301, 0x1d7}, {0xdc, 0x304, 0x1d5}, {0xdc, 0x30c, 0x1d9}, {0xe2, 0x300, 0x1ea7}, {0xe2, 0x301, 0x1ea5}, {0xe2, 0x303, 0x1eab}, {0xe2, 0x309, 0x1ea9}, {0xe4, 0x304, 0x1df}, {0xe5, 0x301, 0x1fb}, {0xe6, 0x301, 0x1fd}, {0xe6, 0x304, 0x1e3}, {0xe7, 0x301, 0x1e09}, {0xea, 0x300, 0x1ec1}, {0xea, 0x301, 0x1ebf}, {0xea, 0x303, 0x1ec5}, {0xea, 0x309, 0x1ec3}, {0xef, 0x301, 0x1e2f}, {0xf4, 0x300, 0x1ed3}, {0xf4, 0x301, 0x1ed1}, {0xf4, 0x303, 0x1ed7}, {0xf4, 0x309, 0x1ed5}, {0xf5, 0x301, 0x1e4d}, {0xf5, 0x304, 0x22d}, {0xf5, 0x308, 0x1e4f}, {0xf6, 0x304, 0x22b}, {0xf8, 0x301, 0x1ff}, {0xfc, 0x300, 0x1dc}, {0xfc, 0x301, 0x1d8}, {0xfc, 0x304, 0x1d6}, {0xfc, 0x30c, 0x1da}, {0x102, 0x300, 0x1eb0}, {0x102, 0x301, 0x1eae}, {0x102, 0x303, 0x1eb4}, {0x102, 0x309, 0x1eb2}, {0x103, 0x300, 0x1eb1}, {0x103, 0x301, 0x1eaf}, {0x103, 0x303, 0x1eb5}, {0x103, 0x309, 0x1eb3}, {0x112, 0x300, 0x1e14}, {0x112, 0x301, 0x1e16}, {0x113, 0x300, 0x1e15}, {0x113, 0x301, 0x1e17}, {0x14c, 0x300, 0x1e50}, {0x14c, 0x301, 0x1e52}, {0x14d, 0x300, 0x1e51}, {0x14d, 0x301, 0x1e53}, {0x15a, 0x307, 0x1e64}, {0x15b, 0x307, 0x1e65}, {0x160, 0x307, 0x1e66}, {0x161, 0x307, 0x1e67}, {0x168, 0x301, 0x1e78}, {0x169, 0x301, 0x1e79}, {0x16a, 0x308, 0x1e7a}, {0x16b, 0x308, 0x1e7b}, {0x17f, 0x307, 0x1e9b}, {0x1a0, 0x300, 0x1edc}, {0x1a0, 0x301, 0x1eda}, {0x1a0, 0x303, 0x1ee0}, {0x1a0, 0x309, 0x1ede}, {0x1a0, 0x323, 0x1ee2}, {0x1a1, 0x300, 0x1edd}, {0x1a1, 0x301, 0x1edb}, {0x1a1, 0x303, 0x1ee1}, {0x1a1, 0x309, 0x1edf}, {0x1a1, 0x323, 0x1ee3}, {0x1af, 0x300, 0x1eea}, {0x1af, 0x301, 0x1ee8}, {0x1af, 0x303, 0x1eee}, {0x1af, 0x309, 0x1eec}, {0x1af, 0x323, 0x1ef0}, {0x1b0, 0x300, 0x1eeb}, {0x1b0, 0x301, 0x1ee9}, {0x1b0, 0x303, 0x1eef}, {0x1b0, 0x309, 0x1eed}, {0x1b0, 0x323, 0x1ef1}, {0x1b7, 0x30c, 0x1ee}, {0x1ea, 0x304, 0x1ec}, {0x1eb, 0x304, 0x1ed}, {0x226, 0x304, 0x1e0}, {0x227, 0x304, 0x1e1}, {0x228, 0x306, 0x1e1c}, {0x229, 0x306, 0x1e1d}, {0x22e, 0x304, 0x230}, {0x22f, 0x304, 0x231}, {0x292, 0x30c, 0x1ef}, {0x391, 0x300, 0x1fba}, {0x391, 0x301, 0x386}, {0x391, 0x304, 0x1fb9}, {0x391, 0x306, 0x1fb8}, {0x391, 0x313, 0x1f08}, {0x391, 0x314, 0x1f09}, {0x391, 0x345, 0x1fbc}, {0x395, 0x300, 0x1fc8}, {0x395, 0x301, 0x388}, {0x395, 0x313, 0x1f18}, {0x395, 0x314, 0x1f19}, {0x397, 0x300, 0x1fca}, {0x397, 0x301, 0x389}, {0x397, 0x313, 0x1f28}, {0x397, 0x314, 0x1f29}, {0x397, 0x345, 0x1fcc}, {0x399, 0x300, 0x1fda}, {0x399, 0x301, 0x38a}, {0x399, 0x304, 0x1fd9}, {0x399, 0x306, 0x1fd8}, {0x399, 0x308, 0x3aa}, {0x399, 0x313, 0x1f38}, {0x399, 0x314, 0x1f39}, {0x39f, 0x300, 0x1ff8}, {0x39f, 0x301, 0x38c}, {0x39f, 0x313, 0x1f48}, {0x39f, 0x314, 0x1f49}, {0x3a1, 0x314, 0x1fec}, {0x3a5, 0x300, 0x1fea}, {0x3a5, 0x301, 0x38e}, {0x3a5, 0x304, 0x1fe9}, {0x3a5, 0x306, 0x1fe8}, {0x3a5, 0x308, 0x3ab}, {0x3a5, 0x314, 0x1f59}, {0x3a9, 0x300, 0x1ffa}, {0x3a9, 0x301, 0x38f}, {0x3a9, 0x313, 0x1f68}, {0x3a9, 0x314, 0x1f69}, {0x3a9, 0x345, 0x1ffc}, {0x3ac, 0x345, 0x1fb4}, {0x3ae, 0x345, 0x1fc4}, {0x3b1, 0x300, 0x1f70}, {0x3b1, 0x301, 0x3ac}, {0x3b1, 0x304, 0x1fb1}, {0x3b1, 0x306, 0x1fb0}, {0x3b1, 0x313, 0x1f00}, {0x3b1, 0x314, 0x1f01}, {0x3b1, 0x342, 0x1fb6}, {0x3b1, 0x345, 0x1fb3}, {0x3b5, 0x300, 0x1f72}, {0x3b5, 0x301, 0x3ad}, {0x3b5, 0x313, 0x1f10}, {0x3b5, 0x314, 0x1f11}, {0x3b7, 0x300, 0x1f74}, {0x3b7, 0x301, 0x3ae}, {0x3b7, 0x313, 0x1f20}, {0x3b7, 0x314, 0x1f21}, {0x3b7, 0x342, 0x1fc6}, {0x3b7, 0x345, 0x1fc3}, {0x3b9, 0x300, 0x1f76}, {0x3b9, 0x301, 0x3af}, {0x3b9, 0x304, 0x1fd1}, {0x3b9, 0x306, 0x1fd0}, {0x3b9, 0x308, 0x3ca}, {0x3b9, 0x313, 0x1f30}, {0x3b9, 0x314, 0x1f31}, {0x3b9, 0x342, 0x1fd6}, {0x3bf, 0x300, 0x1f78}, {0x3bf, 0x301, 0x3cc}, {0x3bf, 0x313, 0x1f40}, {0x3bf, 0x314, 0x1f41}, {0x3c1, 0x313, 0x1fe4}, {0x3c1, 0x314, 0x1fe5}, {0x3c5, 0x300, 0x1f7a}, {0x3c5, 0x301, 0x3cd}, {0x3c5, 0x304, 0x1fe1}, {0x3c5, 0x306, 0x1fe0}, {0x3c5, 0x308, 0x3cb}, {0x3c5, 0x313, 0x1f50}, {0x3c5, 0x314, 0x1f51}, {0x3c5, 0x342, 0x1fe6}, {0x3c9, 0x300, 0x1f7c}, {0x3c9, 0x301, 0x3ce}, {0x3c9, 0x313, 0x1f60}, {0x3c9, 0x314, 0x1f61}, {0x3c9, 0x342, 0x1ff6}, {0x3c9, 0x345, 0x1ff3}, {0x3ca, 0x300, 0x1fd2}, {0x3ca, 0x301, 0x390}, {0x3ca, 0x342, 0x1fd7}, {0x3cb, 0x300, 0x1fe2}, {0x3cb, 0x301, 0x3b0}, {0x3cb, 0x342, 0x1fe7}, {0x3ce, 0x345, 0x1ff4}, {0x3d2, 0x301, 0x3d3}, {0x3d2, 0x308, 0x3d4}, {0x406, 0x308, 0x407}, {0x410, 0x306, 0x4d0}, {0x410, 0x308, 0x4d2}, {0x413, 0x301, 0x403}, {0x415, 0x300, 0x400}, {0x415, 0x306, 0x4d6}, {0x415, 0x308, 0x401}, {0x416, 0x306, 0x4c1}, {0x416, 0x308, 0x4dc}, {0x417, 0x308, 0x4de}, {0x418, 0x300, 0x40d}, {0x418, 0x304, 0x4e2}, {0x418, 0x306, 0x419}, {0x418, 0x308, 0x4e4}, {0x41a, 0x301, 0x40c}, {0x41e, 0x308, 0x4e6}, {0x423, 0x304, 0x4ee}, {0x423, 0x306, 0x40e}, {0x423, 0x308, 0x4f0}, {0x423, 0x30b, 0x4f2}, {0x427, 0x308, 0x4f4}, {0x42b, 0x308, 0x4f8}, {0x42d, 0x308, 0x4ec}, {0x430, 0x306, 0x4d1}, {0x430, 0x308, 0x4d3}, {0x433, 0x301, 0x453}, {0x435, 0x300, 0x450}, {0x435, 0x306, 0x4d7}, {0x435, 0x308, 0x451}, {0x436, 0x306, 0x4c2}, {0x436, 0x308, 0x4dd}, {0x437, 0x308, 0x4df}, {0x438, 0x300, 0x45d}, {0x438, 0x304, 0x4e3}, {0x438, 0x306, 0x439}, {0x438, 0x308, 0x4e5}, {0x43a, 0x301, 0x45c}, {0x43e, 0x308, 0x4e7}, {0x443, 0x304, 0x4ef}, {0x443, 0x306, 0x45e}, {0x443, 0x308, 0x4f1}, {0x443, 0x30b, 0x4f3}, {0x447, 0x308, 0x4f5}, {0x44b, 0x308, 0x4f9}, {0x44d, 0x308, 0x4ed}, {0x456, 0x308, 0x457}, {0x474, 0x30f, 0x476}, {0x475, 0x30f, 0x477}, {0x4d8, 0x308, 0x4da}, {0x4d9, 0x308, 0x4db}, {0x4e8, 0x308, 0x4ea}, {0x4e9, 0x308, 0x4eb}, {0x627, 0x653, 0x622}, {0x627, 0x654, 0x623}, {0x627, 0x655, 0x625}, {0x648, 0x654, 0x624}, {0x64a, 0x654, 0x626}, {0x6c1, 0x654, 0x6c2}, {0x6d2, 0x654, 0x6d3}, {0x6d5, 0x654, 0x6c0}, {0x928, 0x93c, 0x929}, {0x930, 0x93c, 0x931}, {0x933, 0x93c, 0x934}, {0x9c7, 0x9be, 0x9cb}, {0x9c7, 0x9d7, 0x9cc}, {0xb47, 0xb3e, 0xb4b}, {0xb47, 0xb56, 0xb48}, {0xb47, 0xb57, 0xb4c}, {0xb92, 0xbd7, 0xb94}, {0xbc6, 0xbbe, 0xbca}, {0xbc6, 0xbd7, 0xbcc}, {0xbc7, 0xbbe, 0xbcb}, {0xc46, 0xc56, 0xc48}, {0xcbf, 0xcd5, 0xcc0}, {0xcc6, 0xcc2, 0xcca}, {0xcc6, 0xcd5, 0xcc7}, {0xcc6, 0xcd6, 0xcc8}, {0xcca, 0xcd5, 0xccb}, {0xd46, 0xd3e, 0xd4a}, {0xd46, 0xd57, 0xd4c}, {0xd47, 0xd3e, 0xd4b}, {0xdd9, 0xdca, 0xdda}, {0xdd9, 0xdcf, 0xddc}, {0xdd9, 0xddf, 0xdde}, {0xddc, 0xdca, 0xddd}, {0x1025, 0x102e, 0x1026}, {0x1b05, 0x1b35, 0x1b06}, {0x1b07, 0x1b35, 0x1b08}, {0x1b09, 0x1b35, 0x1b0a}, {0x1b0b, 0x1b35, 0x1b0c}, {0x1b0d, 0x1b35, 0x1b0e}, {0x1b11, 0x1b35, 0x1b12}, {0x1b3a, 0x1b35, 0x1b3b}, {0x1b3c, 0x1b35, 0x1b3d}, {0x1b3e, 0x1b35, 0x1b40}, {0x1b3f, 0x1b35, 0x1b41}, {0x1b42, 0x1b35, 0x1b43}, {0x1e36, 0x304, 0x1e38}, {0x1e37, 0x304, 0x1e39}, {0x1e5a, 0x304, 0x1e5c}, {0x1e5b, 0x304, 0x1e5d}, {0x1e62, 0x307, 0x1e68}, {0x1e63, 0x307, 0x1e69}, {0x1ea0, 0x302, 0x1eac}, {0x1ea0, 0x306, 0x1eb6}, {0x1ea1, 0x302, 0x1ead}, {0x1ea1, 0x306, 0x1eb7}, {0x1eb8, 0x302, 0x1ec6}, {0x1eb9, 0x302, 0x1ec7}, {0x1ecc, 0x302, 0x1ed8}, {0x1ecd, 0x302, 0x1ed9}, {0x1f00, 0x300, 0x1f02}, {0x1f00, 0x301, 0x1f04}, {0x1f00, 0x342, 0x1f06}, {0x1f00, 0x345, 0x1f80}, {0x1f01, 0x300, 0x1f03}, {0x1f01, 0x301, 0x1f05}, {0x1f01, 0x342, 0x1f07}, {0x1f01, 0x345, 0x1f81}, {0x1f02, 0x345, 0x1f82}, {0x1f03, 0x345, 0x1f83}, {0x1f04, 0x345, 0x1f84}, {0x1f05, 0x345, 0x1f85}, {0x1f06, 0x345, 0x1f86}, {0x1f07, 0x345, 0x1f87}, {0x1f08, 0x300, 0x1f0a}, {0x1f08, 0x301, 0x1f0c}, {0x1f08, 0x342, 0x1f0e}, {0x1f08, 0x345, 0x1f88}, {0x1f09, 0x300, 0x1f0b}, {0x1f09, 0x301, 0x1f0d}, {0x1f09, 0x342, 0x1f0f}, {0x1f09, 0x345, 0x1f89}, {0x1f0a, 0x345, 0x1f8a}, {0x1f0b, 0x345, 0x1f8b}, {0x1f0c, 0x345, 0x1f8c}, {0x1f0d, 0x345, 0x1f8d}, {0x1f0e, 0x345, 0x1f8e}, {0x1f0f, 0x345, 0x1f8f}, {0x1f10, 0x300, 0x1f12}, {0x1f10, 0x301, 0x1f14}, {0x1f11, 0x300, 0x1f13}, {0x1f11, 0x301, 0x1f15}, {0x1f18, 0x300, 0x1f1a}, {0x1f18, 0x301, 0x1f1c}, {0x1f19, 0x300, 0x1f1b}, {0x1f19, 0x301, 0x1f1d}, {0x1f20, 0x300, 0x1f22}, {0x1f20, 0x301, 0x1f24}, {0x1f20, 0x342, 0x1f26}, {0x1f20, 0x345, 0x1f90}, {0x1f21, 0x300, 0x1f23}, {0x1f21, 0x301, 0x1f25}, {0x1f21, 0x342, 0x1f27}, {0x1f21, 0x345, 0x1f91}, {0x1f22, 0x345, 0x1f92}, {0x1f23, 0x345, 0x1f93}, {0x1f24, 0x345, 0x1f94}, {0x1f25, 0x345, 0x1f95}, {0x1f26, 0x345, 0x1f96}, {0x1f27, 0x345, 0x1f97}, {0x1f28, 0x300, 0x1f2a}, {0x1f28, 0x301, 0x1f2c}, {0x1f28, 0x342, 0x1f2e}, {0x1f28, 0x345, 0x1f98}, {0x1f29, 0x300, 0x1f2b}, {0x1f29, 0x301, 0x1f2d}, {0x1f29, 0x342, 0x1f2f}, {0x1f29, 0x345, 0x1f99}, {0x1f2a, 0x345, 0x1f9a}, {0x1f2b, 0x345, 0x1f9b}, {0x1f2c, 0x345, 0x1f9c}, {0x1f2d, 0x345, 0x1f9d}, {0x1f2e, 0x345, 0x1f9e}, {0x1f2f, 0x345, 0x1f9f}, {0x1f30, 0x300, 0x1f32}, {0x1f30, 0x301, 0x1f34}, {0x1f30, 0x342, 0x1f36}, {0x1f31, 0x300, 0x1f33}, {0x1f31, 0x301, 0x1f35}, {0x1f31, 0x342, 0x1f37}, {0x1f38, 0x300, 0x1f3a}, {0x1f38, 0x301, 0x1f3c}, {0x1f38, 0x342, 0x1f3e}, {0x1f39, 0x300, 0x1f3b}, {0x1f39, 0x301, 0x1f3d}, {0x1f39, 0x342, 0x1f3f}, {0x1f40, 0x300, 0x1f42}, {0x1f40, 0x301, 0x1f44}, {0x1f41, 0x300, 0x1f43}, {0x1f41, 0x301, 0x1f45}, {0x1f48, 0x300, 0x1f4a}, {0x1f48, 0x301, 0x1f4c}, {0x1f49, 0x300, 0x1f4b}, {0x1f49, 0x301, 0x1f4d}, {0x1f50, 0x300, 0x1f52}, {0x1f50, 0x301, 0x1f54}, {0x1f50, 0x342, 0x1f56}, {0x1f51, 0x300, 0x1f53}, {0x1f51, 0x301, 0x1f55}, {0x1f51, 0x342, 0x1f57}, {0x1f59, 0x300, 0x1f5b}, {0x1f59, 0x301, 0x1f5d}, {0x1f59, 0x342, 0x1f5f}, {0x1f60, 0x300, 0x1f62}, {0x1f60, 0x301, 0x1f64}, {0x1f60, 0x342, 0x1f66}, {0x1f60, 0x345, 0x1fa0}, {0x1f61, 0x300, 0x1f63}, {0x1f61, 0x301, 0x1f65}, {0x1f61, 0x342, 0x1f67}, {0x1f61, 0x345, 0x1fa1}, {0x1f62, 0x345, 0x1fa2}, {0x1f63, 0x345, 0x1fa3}, {0x1f64, 0x345, 0x1fa4}, {0x1f65, 0x345, 0x1fa5}, {0x1f66, 0x345, 0x1fa6}, {0x1f67, 0x345, 0x1fa7}, {0x1f68, 0x300, 0x1f6a}, {0x1f68, 0x301, 0x1f6c}, {0x1f68, 0x342, 0x1f6e}, {0x1f68, 0x345, 0x1fa8}, {0x1f69, 0x300, 0x1f6b}, {0x1f69, 0x301, 0x1f6d}, {0x1f69, 0x342, 0x1f6f}, {0x1f69, 0x345, 0x1fa9}, {0x1f6a, 0x345, 0x1faa}, {0x1f6b, 0x345, 0x1fab}, {0x1f6c, 0x345, 0x1fac}, {0x1f6d, 0x345, 0x1fad}, {0x1f6e, 0x345, 0x1fae}, {0x1f6f, 0x345, 0x1faf}, {0x1f70, 0x345, 0x1fb2}, {0x1f74, 0x345, 0x1fc2}, {0x1f7c, 0x345, 0x1ff2}, {0x1fb6, 0x345, 0x1fb7}, {0x1fbf, 0x300, 0x1fcd}, {0x1fbf, 0x301, 0x1fce}, {0x1fbf, 0x342, 0x1fcf}, {0x1fc6, 0x345, 0x1fc7}, {0x1ff6, 0x345, 0x1ff7}, {0x1ffe, 0x300, 0x1fdd}, {0x1ffe, 0x301, 0x1fde}, {0x1ffe, 0x342, 0x1fdf}, {0x2190, 0x338, 0x219a}, {0x2192, 0x338, 0x219b}, {0x2194, 0x338, 0x21ae}, {0x21d0, 0x338, 0x21cd}, {0x21d2, 0x338, 0x21cf}, {0x21d4, 0x338, 0x21ce}, {0x2203, 0x338, 0x2204}, {0x2208, 0x338, 0x2209}, {0x220b, 0x338, 0x220c}, {0x2223, 0x338, 0x2224}, {0x2225, 0x338, 0x2226}, {0x223c, 0x338, 0x2241}, {0x2243, 0x338, 0x2244}, {0x2245, 0x338, 0x2247}, {0x2248, 0x338, 0x2249}, {0x224d, 0x338, 0x226d}, {0x2261, 0x338, 0x2262}, {0x2264, 0x338, 0x2270}, {0x2265, 0x338, 0x2271}, {0x2272, 0x338, 0x2274}, {0x2273, 0x338, 0x2275}, {0x2276, 0x338, 0x2278}, {0x2277, 0x338, 0x2279}, {0x227a, 0x338, 0x2280}, {0x227b, 0x338, 0x2281}, {0x227c, 0x338, 0x22e0}, {0x227d, 0x338, 0x22e1}, {0x2282, 0x338, 0x2284}, {0x2283, 0x338, 0x2285}, {0x2286, 0x338, 0x2288}, {0x2287, 0x338, 0x2289}, {0x2291, 0x338, 0x22e2}, {0x2292, 0x338, 0x22e3}, {0x22a2, 0x338, 0x22ac}, {0x22a8, 0x338, 0x22ad}, {0x22a9, 0x338, 0x22ae}, {0x22ab, 0x338, 0x22af}, {0x22b2, 0x338, 0x22ea}, {0x22b3, 0x338, 0x22eb}, {0x22b4, 0x338, 0x22ec}, {0x22b5, 0x338, 0x22ed}, {0x3046, 0x3099, 0x3094}, {0x304b, 0x3099, 0x304c}, {0x304d, 0x3099, 0x304e}, {0x304f, 0x3099, 0x3050}, {0x3051, 0x3099, 0x3052}, {0x3053, 0x3099, 0x3054}, {0x3055, 0x3099, 0x3056}, {0x3057, 0x3099, 0x3058}, {0x3059, 0x3099, 0x305a}, {0x305b, 0x3099, 0x305c}, {0x305d, 0x3099, 0x305e}, {0x305f, 0x3099, 0x3060}, {0x3061, 0x3099, 0x3062}, {0x3064, 0x3099, 0x3065}, {0x3066, 0x3099, 0x3067}, {0x3068, 0x3099, 0x3069}, {0x306f, 0x3099, 0x3070}, {0x306f, 0x309a, 0x3071}, {0x3072, 0x3099, 0x3073}, {0x3072, 0x309a, 0x3074}, {0x3075, 0x3099, 0x3076}, {0x3075, 0x309a, 0x3077}, {0x3078, 0x3099, 0x3079}, {0x3078, 0x309a, 0x307a}, {0x307b, 0x3099, 0x307c}, {0x307b, 0x309a, 0x307d}, {0x309d, 0x3099, 0x309e}, {0x30a6, 0x3099, 0x30f4}, {0x30ab, 0x3099, 0x30ac}, {0x30ad, 0x3099, 0x30ae}, {0x30af, 0x3099, 0x30b0}, {0x30b1, 0x3099, 0x30b2}, {0x30b3, 0x3099, 0x30b4}, {0x30b5, 0x3099, 0x30b6}, {0x30b7, 0x3099, 0x30b8}, {0x30b9, 0x3099, 0x30ba}, {0x30bb, 0x3099, 0x30bc}, {0x30bd, 0x3099, 0x30be}, {0x30bf, 0x3099, 0x30c0}, {0x30c1, 0x3099, 0x30c2}, {0x30c4, 0x3099, 0x30c5}, {0x30c6, 0x3099, 0x30c7}, {0x30c8, 0x3099, 0x30c9}, {0x30cf, 0x3099, 0x30d0}, {0x30cf, 0x309a, 0x30d1}, {0x30d2, 0x3099, 0x30d3}, {0x30d2, 0x309a, 0x30d4}, {0x30d5, 0x3099, 0x30d6}, {0x30d5, 0x309a, 0x30d7}, {0x30d8, 0x3099, 0x30d9}, {0x30d8, 0x309a, 0x30da}, {0x30db, 0x3099, 0x30dc}, {0x30db, 0x309a, 0x30dd}, {0x30ef, 0x3099, 0x30f7}, {0x30f0, 0x3099, 0x30f8}, {0x30f1, 0x3099, 0x30f9}, {0x30f2, 0x3099, 0x30fa}, {0x30fd, 0x3099, 0x30fe}, {0x105d2, 0x307, 0x105c9}, {0x105da, 0x307, 0x105e4}, {0x11099, 0x110ba, 0x1109a}, {0x1109b, 0x110ba, 0x1109c}, {0x110a5, 0x110ba, 0x110ab}, {0x11131, 0x11127, 0x1112e}, {0x11132, 0x11127, 0x1112f}, {0x11347, 0x1133e, 0x1134b}, {0x11347, 0x11357, 0x1134c}, {0x11382, 0x113c9, 0x11383}, {0x11384, 0x113bb, 0x11385}, {0x1138b, 0x113c2, 0x1138e}, {0x11390, 0x113c9, 0x11391}, {0x113c2, 0x113b8, 0x113c7}, {0x113c2, 0x113c2, 0x113c5}, {0x113c2, 0x113c9, 0x113c8}, {0x114b9, 0x114b0, 0x114bc}, {0x114b9, 0x114ba, 0x114bb}, {0x114b9, 0x114bd, 0x114be}, {0x115b8, 0x115af, 0x115ba}, {0x115b9, 0x115af, 0x115bb}, {0x11935, 0x11930, 0x11938}, {0x1611e, 0x1611e, 0x16121}, {0x1611e, 0x1611f, 0x16123}, {0x1611e, 0x16120, 0x16125}, {0x1611e, 0x16129, 0x16122}, {0x16121, 0x1611f, 0x16126}, {0x16121, 0x16120, 0x16128}, {0x16122, 0x1611f, 0x16127}, {0x16129, 0x1611f, 0x16124}, {0x16d63, 0x16d67, 0x16d69}, {0x16d67, 0x16d67, 0x16d68}, {0x16d69, 0x16d67, 0x16d6a}, };
    uint32_t unicode_value(std::span<const UnicodeRange> ranges, uint32_t cp) {
        auto it = std::upper_bound(ranges.begin(), ranges.end(), cp, [](uint32_t c, const UnicodeRange &r) { return c < r.first; });
        return it != ranges.begin() && cp <= (it - 1)->last ? (it - 1)->value : 0;
    }
    uint32_t combining_class(uint32_t cp) { return unicode_value(combining_classes, cp); }
    constexpr uint32_t hangul_base = 0xac00, lead_base = 0x1100, vowel_base = 0x1161, tail_base = 0x11a7;
    void decompose(uint32_t cp, std::vector<uint32_t> &out) {
        if (cp >= hangul_base && cp < hangul_base + 11172) {
            auto syllable = cp - hangul_base;
            out.push_back(lead_base + syllable / 588);
            out.push_back(vowel_base + syllable / 28 % 21);
            if (syllable % 28) out.push_back(tail_base + syllable % 28);
            return;
        }
        auto it = std::lower_bound(std::begin(decompositions), std::end(decompositions), cp, [](const Decomposition &d, uint32_t c){ return d.code < c; });
        if (it == std::end(decompositions) || it->code != cp) {
            out.push_back(cp);
            return;
        }
        decompose(it->first, out);
        if (it->second) decompose(it->second, out);
    }
    uint32_t compose(uint32_t first, uint32_t second) {
        if (first >= lead_base && first < lead_base + 19 && second >= vowel_base && second < vowel_base + 21)
            return hangul_base + ((first - lead_base) * 21 + second - vowel_base) * 28;
        if (first >= hangul_base && first < hangul_base + 11172 && (first - hangul_base) % 28 == 0 && second > tail_base && second < tail_base + 28)
            return first + second - tail_base;
        auto pair = std::pair{first, second};
        auto it = std::lower_bound(std::begin(compositions), std::end(compositions), pair, [](const Composition &c, auto key) { return std::pair{c.first, c.second} < key; });
        if (it != std::end(compositions) && it->first == first && it->second == second) return it->code;
        return 0;
    }
    std::string normalize_nfc(std::string_view text) {
        std::vector<uint32_t> chars;
        for (size_t i = 0; i < text.size();) decompose(next_utf8(text, i), chars);
        for (size_t first = 0; first < chars.size();) {
            if (combining_class(chars[first]) == 0) ++first;
            size_t last = first;
            while (last < chars.size() && combining_class(chars[last]) != 0) ++last;
            std::stable_sort(chars.begin() + first, chars.begin() + last, [](auto a, auto b) { return combining_class(a) < combining_class(b); });
            first = last;
        }
        size_t used = 0;
        size_t starter = chars.size();
        uint32_t previous_class = 0;
        for (uint32_t cp : chars) {
            uint32_t cls = combining_class(cp);
            if (starter < used && (previous_class == 0 || previous_class < cls)) {
                if (uint32_t combined = compose(chars[starter], cp)) {
                    chars[starter] = combined;
                    continue;
                }
            }
            if (cls == 0) starter = used;
            chars[used++] = cp;
            previous_class = cls;
        }
        std::string result;
        for (size_t i = 0; i < used; ++i) append_utf8(result, chars[i]);
        return result;
    }
    bool unicode_mark(uint32_t cp) {
        static constexpr std::pair<uint32_t, uint32_t> ranges[] = {{0x300, 0x36f}, {0x483, 0x489}, {0x591, 0x5bd}, {0x5bf, 0x5bf}, {0x5c1, 0x5c2}, {0x5c4, 0x5c5}, {0x5c7, 0x5c9}, {0x610, 0x61a}, {0x64b, 0x65f}, {0x670, 0x670}, {0x6d6, 0x6dc}, {0x6df, 0x6e4}, {0x6e7, 0x6e8}, {0x6ea, 0x6ed}, {0x711, 0x711}, {0x730, 0x74a}, {0x7a6, 0x7b0}, {0x7eb, 0x7f3}, {0x7fd, 0x7fd}, {0x816, 0x819}, {0x81b, 0x823}, {0x825, 0x827}, {0x829, 0x82d}, {0x859, 0x85b}, {0x897, 0x89f}, {0x8ca, 0x8e1}, {0x8e3, 0x903}, {0x93a, 0x93c}, {0x93e, 0x94f}, {0x951, 0x957}, {0x962, 0x963}, {0x981, 0x983}, {0x9bc, 0x9bc}, {0x9be, 0x9c4}, {0x9c7, 0x9c8}, {0x9cb, 0x9cd}, {0x9d7, 0x9d7}, {0x9e2, 0x9e3}, {0x9fe, 0x9fe}, {0xa01, 0xa03}, {0xa3c, 0xa3c}, {0xa3e, 0xa42}, {0xa47, 0xa48}, {0xa4b, 0xa4d}, {0xa51, 0xa51}, {0xa70, 0xa71}, {0xa75, 0xa75}, {0xa81, 0xa83}, {0xabc, 0xabc}, {0xabe, 0xac5}, {0xac7, 0xac9}, {0xacb, 0xacd}, {0xae2, 0xae3}, {0xafa, 0xaff}, {0xb01, 0xb03}, {0xb3c, 0xb3c}, {0xb3e, 0xb44}, {0xb47, 0xb48}, {0xb4b, 0xb4d}, {0xb53, 0xb57}, {0xb62, 0xb63}, {0xb82, 0xb82}, {0xbbe, 0xbc2}, {0xbc6, 0xbc8}, {0xbca, 0xbcd}, {0xbd7, 0xbd7}, {0xc00, 0xc04}, {0xc3c, 0xc3c}, {0xc3e, 0xc44}, {0xc46, 0xc48}, {0xc4a, 0xc4d}, {0xc55, 0xc56}, {0xc62, 0xc63}, {0xc81, 0xc83}, {0xcbc, 0xcbc}, {0xcbe, 0xcc4}, {0xcc6, 0xcc8}, {0xcca, 0xccd}, {0xcd5, 0xcd6}, {0xce2, 0xce3}, {0xcf3, 0xcf3}, {0xd00, 0xd03}, {0xd3b, 0xd3c}, {0xd3e, 0xd44}, {0xd46, 0xd48}, {0xd4a, 0xd4d}, {0xd57, 0xd57}, {0xd62, 0xd63}, {0xd81, 0xd83}, {0xdca, 0xdca}, {0xdcf, 0xdd4}, {0xdd6, 0xdd6}, {0xdd8, 0xddf}, {0xdf2, 0xdf3}, {0xe31, 0xe31}, {0xe34, 0xe3a}, {0xe47, 0xe4e}, {0xeb1, 0xeb1}, {0xeb4, 0xebc}, {0xec8, 0xece}, {0xf18, 0xf19}, {0xf35, 0xf35}, {0xf37, 0xf37}, {0xf39, 0xf39}, {0xf3e, 0xf3f}, {0xf71, 0xf84}, {0xf86, 0xf87}, {0xf8d, 0xf97}, {0xf99, 0xfbc}, {0xfc6, 0xfc6}, {0x102b, 0x103e}, {0x1056, 0x1059}, {0x105e, 0x1060}, {0x1062, 0x1064}, {0x1067, 0x106d}, {0x1071, 0x1074}, {0x1082, 0x108d}, {0x108f, 0x108f}, {0x109a, 0x109d}, {0x135d, 0x135f}, {0x1712, 0x1715}, {0x1732, 0x1734}, {0x1752, 0x1753}, {0x1772, 0x1773}, {0x17b4, 0x17d3}, {0x17dd, 0x17dd}, {0x180b, 0x180d}, {0x180f, 0x180f}, {0x1885, 0x1886}, {0x18a9, 0x18a9}, {0x1920, 0x192b}, {0x1930, 0x193b}, {0x1a17, 0x1a1b}, {0x1a55, 0x1a5e}, {0x1a60, 0x1a7c}, {0x1a7f, 0x1a7f}, {0x1ab0, 0x1af0}, {0x1b00, 0x1b04}, {0x1b34, 0x1b44}, {0x1b6b, 0x1b73}, {0x1b80, 0x1b82}, {0x1ba1, 0x1bad}, {0x1be6, 0x1bf3}, {0x1c24, 0x1c37}, {0x1cd0, 0x1cd2}, {0x1cd4, 0x1ce8}, {0x1ced, 0x1ced}, {0x1cf4, 0x1cf4}, {0x1cf7, 0x1cf9}, {0x1dc0, 0x1dff}, {0x20d0, 0x20f0}, {0x2cef, 0x2cf1}, {0x2d7f, 0x2d7f}, {0x2de0, 0x2dff}, {0x302a, 0x302f}, {0x3099, 0x309a}, {0xa66f, 0xa672}, {0xa674, 0xa67d}, {0xa69e, 0xa69f}, {0xa6f0, 0xa6f1}, {0xa802, 0xa802}, {0xa806, 0xa806}, {0xa80b, 0xa80b}, {0xa823, 0xa827}, {0xa82c, 0xa82c}, {0xa880, 0xa881}, {0xa8b4, 0xa8c5}, {0xa8e0, 0xa8f1}, {0xa8ff, 0xa8ff}, {0xa926, 0xa92d}, {0xa947, 0xa953}, {0xa980, 0xa983}, {0xa9b3, 0xa9c0}, {0xa9e5, 0xa9e5}, {0xaa29, 0xaa36}, {0xaa43, 0xaa43}, {0xaa4c, 0xaa4d}, {0xaa7b, 0xaa7d}, {0xaab0, 0xaab0}, {0xaab2, 0xaab4}, {0xaab7, 0xaab8}, {0xaabe, 0xaabf}, {0xaac1, 0xaac1}, {0xaaeb, 0xaaef}, {0xaaf5, 0xaaf6}, {0xabe3, 0xabea}, {0xabec, 0xabed}, {0xfb1e, 0xfb1e}, {0xfe00, 0xfe0f}, {0xfe20, 0xfe2f}, {0x101fd, 0x101fd}, {0x102e0, 0x102e0}, {0x10376, 0x1037a}, {0x10a01, 0x10a03}, {0x10a05, 0x10a06}, {0x10a0c, 0x10a0f}, {0x10a38, 0x10a3a}, {0x10a3f, 0x10a3f}, {0x10ae5, 0x10ae6}, {0x10d24, 0x10d27}, {0x10d69, 0x10d6d}, {0x10eab, 0x10eac}, {0x10ecb, 0x10ecf}, {0x10ef0, 0x10eff}, {0x10f46, 0x10f50}, {0x10f82, 0x10f85}, {0x11000, 0x11002}, {0x11038, 0x11046}, {0x11070, 0x11070}, {0x11073, 0x11074}, {0x1107f, 0x11082}, {0x110b0, 0x110ba}, {0x110c2, 0x110c2}, {0x11100, 0x11102}, {0x11127, 0x11134}, {0x11145, 0x11146}, {0x11173, 0x11173}, {0x11180, 0x11182}, {0x111b3, 0x111c0}, {0x111c9, 0x111cc}, {0x111ce, 0x111cf}, {0x1122c, 0x11237}, {0x1123e, 0x1123e}, {0x11241, 0x11241}, {0x112df, 0x112ea}, {0x11300, 0x11303}, {0x1133b, 0x1133c}, {0x1133e, 0x11344}, {0x11347, 0x11348}, {0x1134b, 0x1134d}, {0x11357, 0x11357}, {0x11362, 0x11363}, {0x11366, 0x1136c}, {0x11370, 0x11374}, {0x113b8, 0x113c0}, {0x113c2, 0x113c2}, {0x113c5, 0x113c5}, {0x113c7, 0x113ca}, {0x113cc, 0x113d0}, {0x113d2, 0x113d2}, {0x113e1, 0x113e2}, {0x11435, 0x11446}, {0x1145e, 0x1145e}, {0x114b0, 0x114c3}, {0x115af, 0x115b5}, {0x115b8, 0x115c0}, {0x115dc, 0x115dd}, {0x11630, 0x11640}, {0x116ab, 0x116b7}, {0x1171d, 0x1172b}, {0x1182c, 0x1183a}, {0x11930, 0x11935}, {0x11937, 0x11938}, {0x1193b, 0x1193e}, {0x11940, 0x11940}, {0x11942, 0x11943}, {0x119d1, 0x119d7}, {0x119da, 0x119e0}, {0x119e4, 0x119e4}, {0x11a01, 0x11a0a}, {0x11a33, 0x11a39}, {0x11a3b, 0x11a3e}, {0x11a47, 0x11a47}, {0x11a51, 0x11a5b}, {0x11a8a, 0x11a99}, {0x11b60, 0x11b67}, {0x11c2f, 0x11c36}, {0x11c38, 0x11c3f}, {0x11c92, 0x11ca7}, {0x11ca9, 0x11cb6}, {0x11d31, 0x11d36}, {0x11d3a, 0x11d3a}, {0x11d3c, 0x11d3d}, {0x11d3f, 0x11d45}, {0x11d47, 0x11d47}, {0x11d8a, 0x11d8e}, {0x11d90, 0x11d91}, {0x11d93, 0x11d97}, {0x11df0, 0x11df0}, {0x11ef3, 0x11ef6}, {0x11f00, 0x11f01}, {0x11f03, 0x11f03}, {0x11f34, 0x11f3a}, {0x11f3e, 0x11f42}, {0x11f5a, 0x11f5a}, {0x13440, 0x13440}, {0x13447, 0x13455}, {0x1611e, 0x1612f}, {0x16af0, 0x16af4}, {0x16b30, 0x16b36}, {0x16f4f, 0x16f4f}, {0x16f51, 0x16f87}, {0x16f8f, 0x16f92}, {0x16fe4, 0x16fe4}, {0x16ff0, 0x16ff1}, {0x1bc9d, 0x1bc9e}, {0x1cf00, 0x1cf2d}, {0x1cf30, 0x1cf46}, {0x1d127, 0x1d128}, {0x1d165, 0x1d169}, {0x1d16d, 0x1d172}, {0x1d17b, 0x1d182}, {0x1d185, 0x1d18b}, {0x1d1aa, 0x1d1ad}, {0x1d242, 0x1d244}, {0x1d250, 0x1d252}, {0x1d25b, 0x1d25c}, {0x1d25f, 0x1d25f}, {0x1d280, 0x1d281}, {0x1da00, 0x1da36}, {0x1da3b, 0x1da6c}, {0x1da75, 0x1da75}, {0x1da84, 0x1da84}, {0x1da9b, 0x1da9f}, {0x1daa1, 0x1daaf}, {0x1e000, 0x1e006}, {0x1e008, 0x1e018}, {0x1e01b, 0x1e021}, {0x1e023, 0x1e024}, {0x1e026, 0x1e02a}, {0x1e08f, 0x1e08f}, {0x1e130, 0x1e136}, {0x1e2ae, 0x1e2ae}, {0x1e2ec, 0x1e2ef}, {0x1e4ec, 0x1e4ef}, {0x1e5ee, 0x1e5ef}, {0x1e6e3, 0x1e6e3}, {0x1e6e6, 0x1e6e6}, {0x1e6ee, 0x1e6ef}, {0x1e6f5, 0x1e6f5}, {0x1e8d0, 0x1e8d6}, {0x1e944, 0x1e94a}, {0xe0100, 0xe01ef}};
        auto it = std::lower_bound(std::begin(ranges), std::end(ranges), cp, [](auto range, uint32_t c) { return range.second < c; });
        return it != std::end(ranges) && it->first <= cp;
    }

    uint32_t unicode_category(uint32_t cp) { return unicode_value(categories, cp); }
}

#ifndef MINLM_NO_MAIN
int main(int argc, char **argv) {
    try {
        return minlm::cli(argc, argv);
    } catch (const std::exception &error) {
        std::cerr << "minlm: " << error.what() << '\n';
        return 1;
    }
}
#endif
