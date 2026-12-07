#pragma once
// COOP_PLAYER_NAMES_V044: display names only; player identity is still seat 0..3.
#include <array>
#include <atomic>
#include <mutex>
#include <string>

namespace coop_player_names {
constexpr size_t limit = 16;
inline bool allowed(wchar_t c) {
    const unsigned u=static_cast<unsigned>(c);
    // Single-line BMP text (including accented Latin). Exclude control,
    // surrogate, line separator, bidi control and noncharacter code points.
    return u>=32 && u<=0xFFFD && !(u>=0x7F && u<=0x9F) &&
        !(u>=0xD800 && u<=0xDFFF) && !(u>=0xFDD0 && u<=0xFDEF) &&
        !(u>=0x200B && u<=0x200F) && !(u>=0x2028 && u<=0x202E) &&
        !(u>=0x2060 && u<=0x206F) && u!=0xFEFF;
}
inline std::wstring clean(const std::wstring& in) {
    std::wstring out;
    for (auto c:in) {
        if (!allowed(c) || (out.empty() && c==L' ')) continue;
        if (out.size()==limit) break;
        out+=c;
    }
    while (!out.empty() && out.back()==L' ') out.pop_back();
    return out;
}
inline std::string encode(const std::wstring& in) {
    std::string out;
    for (auto c:clean(in)) {
        unsigned u=static_cast<unsigned>(c);
        if (u<0x80) out+=char(u);
        else if (u<0x800) { out+=char(0xC0|(u>>6)); out+=char(0x80|(u&63)); }
        else { out+=char(0xE0|(u>>12)); out+=char(0x80|((u>>6)&63)); out+=char(0x80|(u&63)); }
    }
    return out;
}
inline std::wstring decode(const std::string& in) {
    std::wstring out;
    for (size_t i=0;i<in.size();) {
        unsigned u=static_cast<unsigned char>(in[i++]);
        if (u>=0x80) {
            unsigned count=0,min=0;
            if (u>=0xC2 && u<=0xDF) { u&=31;count=1;min=0x80; }
            else if (u>=0xE0 && u<=0xEF) { u&=15;count=2;min=0x800; }
            else return {}; // malformed UTF-8 or outside BMP
            if (count>in.size()-i) return {};
            for (unsigned j=0;j<count;++j) {
                unsigned b=static_cast<unsigned char>(in[i++]);
                if ((b&0xC0)!=0x80) return {};
                u=(u<<6)|(b&63);
            }
            if (u<min || (u>=0xD800 && u<=0xDFFF)) return {};
        }
        out+=static_cast<wchar_t>(u);
    }
    return clean(out);
}
class Store {
    mutable std::mutex mu;
    std::array<std::wstring,4> names{};
    std::atomic<unsigned> revision_{0};
public:
    std::wstring get(int p) const {
        if (p<0 || p>=4) return {};
        std::lock_guard<std::mutex> lock(mu); return names[p];
    }
    void set(int p,const std::wstring& value) {
        if (p<0 || p>=4) return;
        const auto v=clean(value);
        std::lock_guard<std::mutex> lock(mu);
        if (names[p]!=v) { names[p]=v; revision_.fetch_add(1,std::memory_order_release); }
    }
    unsigned revision() const { return revision_.load(std::memory_order_acquire); }
};
struct Draft {
    int seat=-1;
    std::wstring text;
    bool all=false;
    bool active() const { return seat>=0; }
    void begin(int p,const std::wstring& value) { seat=p; text=clean(value); all=true; }
    void cancel() { seat=-1; text.clear(); all=false; }
    void clear() { text.clear(); all=false; }
    void append(wchar_t c) {
        if (!allowed(c)) return;
        if (all) clear();
        if (text.size()<limit) text+=c;
    }
    void backspace() {
        if (all) clear(); else if (!text.empty()) text.pop_back();
    }
};
} // namespace coop_player_names
