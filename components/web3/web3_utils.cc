#include "web3_utils.h"
#include <cJSON.h>
#include <cctype>
#include <cstdlib>

// ParseU64Hex: parse hex string to uint64_t (low 64 bits)
bool ParseU64Hex(const std::string& hex, uint64_t& out) {
    if (!IsHex(hex)) return false;
    std::string h = hex.substr(2);
    if (h.empty()) return false;
    out = 0;
    for (char c : h) {
        int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else return false;
        out = out * 16 + static_cast<uint64_t>(v);
    }
    return true;
}

bool ParseI64Hex(const std::string& hex, int64_t& out) {
    uint64_t u;
    if (!ParseU64Hex(hex, u)) return false;
    out = static_cast<int64_t>(u);
    return true;
}

std::string ParseHexToDec(const std::string& hex) {
    if (!IsHex(hex)) return "0";
    std::string h = hex.substr(2);
    if (h.empty()) return "0";
    // Simple decimal conversion for display purposes
    std::vector<int> dec = {0};
    for (char c : h) {
        int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else continue;
        int carry = v;
        for (auto it = dec.rbegin(); it != dec.rend(); ++it) {
            int x = *it * 16 + carry;
            *it = x % 10;
            carry = x / 10;
        }
        while (carry > 0) {
            dec.insert(dec.begin(), carry % 10);
            carry /= 10;
        }
    }
    std::string out;
    size_t i = 0;
    while (i + 1 < dec.size() && dec[i] == 0) ++i;
    for (; i < dec.size(); ++i) out.push_back('0' + dec[i]);
    return out.empty() ? "0" : out;
}
