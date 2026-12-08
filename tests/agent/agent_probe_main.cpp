// blackbox_agent_probe: drives the bb-agent tokenizer and chat template from the Python test
// suite (python/tests/test_agent_parity.py), which compares every result with bb_lm.tokenizer.
//
//   encode  <tok.bbtok> <as_text|allow|reject> <in> <out>   in: texts separated by NUL bytes
//   nfc     <in> <out>                                       out: hex of NFC UTF-8 per text
//   pretok  <in> <out>                                       out: chunk lengths (code points)
//   decode  <tok.bbtok> <in> <out>                           in: one id list per line; out: hex
//   chat    <tok.bbtok> <spec.json> <out>                    spec: {"messages":[...],"tools":[...]|null,
//                                                                   "add_bos":b,"add_generation_prompt":b}
//   rewrite <tok.bbtok> <out.bbtok>                          Tokenizer::to_bytes()
//   unicode-version                                          prints the tables' Unicode version
//
// Each output line is either the result or "ERR <message>". Exit 0 unless usage is wrong or a
// file cannot be read/written.

#include "blackbox/agent/chat.hpp"
#include "blackbox/agent/tokenizer.hpp"
#include "blackbox/contracts/document.hpp"

#include <cstdio>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace blackbox;
using namespace blackbox::agent;

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot read " + path);
    }
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<std::string> split_nul(const std::string& data) {
    std::vector<std::string> out;
    std::string cur;
    for (const char c : data) {
        if (c == '\0') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    return out;  // every text is NUL-terminated by the writer
}

std::string hex(std::string_view bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (const char c : bytes) {
        const auto u = static_cast<unsigned char>(c);
        out.push_back(kHex[u >> 4]);
        out.push_back(kHex[u & 15]);
    }
    return out;
}

std::string join(const std::vector<std::uint32_t>& ids) {
    std::string out;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        out += (i ? " " : "") + std::to_string(ids[i]);
    }
    return out;
}

std::string to_utf8(const std::u32string& s) {
    std::string out;
    for (const char32_t c : s) {
        utf8_append(out, c);
    }
    return out;
}

Role parse_role(const std::string& r) {
    if (r == "system") {
        return Role::system;
    }
    if (r == "assistant") {
        return Role::assistant;
    }
    if (r == "tool") {
        return Role::tool;
    }
    return Role::user;
}

int run(const std::vector<std::string>& a) {
    if (a.size() == 1 && a[0] == "unicode-version") {
        std::cout << unicode_version() << '\n';
        return 0;
    }
    if (a.size() == 5 && a[0] == "encode") {
        const Tokenizer tok = Tokenizer::load(a[1]);
        const SpecialMode mode = a[2] == "allow" ? SpecialMode::allow
                                 : a[2] == "reject" ? SpecialMode::reject
                                                    : SpecialMode::as_text;
        std::ofstream out(a[4], std::ios::binary);
        for (const std::string& text : split_nul(read_file(a[3]))) {
            try {
                out << join(tok.encode(text, mode)) << "\n";
            } catch (const std::exception& e) {
                out << "ERR " << e.what() << "\n";
            }
        }
        return 0;
    }
    if (a.size() == 3 && (a[0] == "nfc" || a[0] == "pretok")) {
        std::ofstream out(a[2], std::ios::binary);
        for (const std::string& text : split_nul(read_file(a[1]))) {
            std::u32string cps;
            if (!utf8_decode(text, cps)) {
                out << "ERR invalid UTF-8\n";
                continue;
            }
            if (a[0] == "nfc") {
                out << hex(to_utf8(normalize_nfc(cps))) << "\n";
            } else {
                std::string line;
                for (const auto& [b, e] : pretokenize(cps)) {
                    line += (line.empty() ? "" : " ") + std::to_string(e - b);
                }
                out << line << "\n";
            }
        }
        return 0;
    }
    if (a.size() == 4 && a[0] == "decode") {
        const Tokenizer tok = Tokenizer::load(a[1]);
        std::istringstream in(read_file(a[2]));
        std::ofstream out(a[3], std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
            std::vector<std::uint32_t> ids;
            std::istringstream fields(line);
            std::uint32_t id = 0;
            while (fields >> id) {
                ids.push_back(id);
            }
            try {
                out << hex(tok.decode_text(ids)) << "\n";
            } catch (const std::exception& e) {
                out << "ERR " << e.what() << "\n";
            }
        }
        return 0;
    }
    if (a.size() == 4 && a[0] == "chat") {
        const Tokenizer tok = Tokenizer::load(a[1]);
        const ChatTemplate chat(tok);
        const contracts::DocumentResult doc = contracts::parse_json(read_file(a[2]));
        std::ofstream out(a[3], std::ios::binary);
        if (!doc.root) {
            out << "ERR bad spec\n";
            return 0;
        }
        std::vector<ChatMessage> messages;
        for (const contracts::Node& m : doc.root->find("messages")->items()) {
            ChatMessage msg;
            msg.role = parse_role(m.find("role")->as_string());
            msg.content = m.find("content")->as_string();
            if (const contracts::Node* n = m.find("name")) {
                msg.name = n->as_string();
            }
            if (const contracts::Node* calls = m.find("tool_calls")) {
                for (const contracts::Node& c : calls->items()) {
                    msg.tool_calls.push_back({c.find("name")->as_string(), c.find("arguments")->as_string()});
                }
            }
            messages.push_back(std::move(msg));
        }
        std::optional<std::string> tools;
        if (const contracts::Node* t = doc.root->find("tools"); t != nullptr && !t->is(contracts::NodeKind::null)) {
            tools = t->as_string();
        }
        try {
            out << join(chat.encode_chat(messages, tools, doc.root->find("add_bos")->as_bool(),
                                         doc.root->find("add_generation_prompt")->as_bool()))
                << "\n";
        } catch (const std::exception& e) {
            out << "ERR " << e.what() << "\n";
        }
        return 0;
    }
    if (a.size() == 3 && a[0] == "rewrite") {
        const std::vector<std::byte> bytes = Tokenizer::load(a[1]).to_bytes();
        std::ofstream out(a[2], std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        return out ? 0 : 1;
    }
    std::cerr << "usage: see the header of tests/agent/agent_probe_main.cpp\n";
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return run(std::vector<std::string>(argv + 1, argv + argc));
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}
