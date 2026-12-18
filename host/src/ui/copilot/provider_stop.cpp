#include "ui/copilot/provider_stop.h"

#include <nlohmann/json.hpp>

#include <cctype>
#include <cstring>

namespace ui {
namespace {

std::string lower(const std::string& s) {
    std::string out = s;
    for (auto& c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

// The balanced {...} starting at *open*, honouring JSON strings; empty when unbalanced.
std::string balancedObject(const std::string& text, size_t open) {
    int depth = 0;
    bool inString = false;
    for (size_t i = open; i < text.size(); ++i) {
        const char c = text[i];
        if (inString) {
            if (c == '\\') ++i;
            else if (c == '"') inString = false;
            continue;
        }
        if (c == '"') inString = true;
        else if (c == '{') ++depth;
        else if (c == '}' && --depth == 0) return text.substr(open, i - open + 1);
    }
    return {};
}

// The three-digit status right before *pos* ("429 {"), or 0.
int statusBefore(const std::string& text, size_t pos) {
    size_t end = pos;
    while (end > 0 && text[end - 1] == ' ') --end;
    if (end < 3) return 0;
    const size_t start = end - 3;
    for (size_t i = start; i < end; ++i)
        if (!std::isdigit((unsigned char)text[i])) return 0;
    if (start > 0 && std::isalnum((unsigned char)text[start - 1])) return 0;
    return std::atoi(text.substr(start, 3).c_str());
}

// A status that leads the text or a line, or follows "http "/"status ".
int leadingStatus(const std::string& low) {
    for (size_t line = 0; line < low.size();) {
        size_t p = line;
        while (p < low.size() && low[p] == ' ') ++p;
        for (const char* prefix : {"http ", "status ", "error "})
            if (low.compare(p, std::strlen(prefix), prefix) == 0) p += std::strlen(prefix);
        if (p + 3 <= low.size() && std::isdigit((unsigned char)low[p]) &&
            std::isdigit((unsigned char)low[p + 1]) && std::isdigit((unsigned char)low[p + 2]) &&
            (p + 3 == low.size() || !std::isalnum((unsigned char)low[p + 3])))
            return std::atoi(low.substr(p, 3).c_str());
        const size_t nl = low.find('\n', line);
        if (nl == std::string::npos) break;
        line = nl + 1;
    }
    return 0;
}

bool has(const std::string& low, const char* needle) {
    return low.find(needle) != std::string::npos;
}

// "used up; pick a free model" -> "used up. Pick a free model", ending in a full stop.
std::string asSentence(std::string s) {
    while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
    size_t b = 0;
    while (b < s.size() && std::isspace((unsigned char)s[b])) ++b;
    s.erase(0, b);
    for (size_t p = s.find("; "); p != std::string::npos; p = s.find("; ", p + 2)) {
        if (p + 2 < s.size() && std::islower((unsigned char)s[p + 2])) {
            s.replace(p, 2, ". ");
            s[p + 2] = (char)std::toupper((unsigned char)s[p + 2]);
        }
    }
    if (!s.empty() && s.back() != '.' && s.back() != '!' && s.back() != '?') s += '.';
    return s;
}

}  // namespace

ProviderStop classifyProviderStop(const std::string& text) {
    ProviderStop out;
    if (text.empty()) return out;
    std::string code, message;
    int status = 0;

    // 1. A JSON error body anywhere in the text.
    for (size_t open = text.find('{'), tries = 0; open != std::string::npos && tries < 8;
         open = text.find('{', open + 1), ++tries) {
        const std::string blob = balancedObject(text, open);
        if (blob.empty()) continue;
        const auto j = nlohmann::json::parse(blob, nullptr, false);
        if (!j.is_object()) continue;
        const auto err = j.find("error");
        if (err == j.end()) continue;
        if (err->is_object()) {
            for (const char* key : {"type", "code"}) {
                const auto v = err->find(key);
                if (v != err->end() && v->is_string() && code.empty()) code = v->get<std::string>();
            }
            const auto m = err->find("message");
            if (m != err->end() && m->is_string()) message = m->get<std::string>();
        } else if (err->is_string()) {
            message = err->get<std::string>();
        }
        status = statusBefore(text, open);
        if (!code.empty() || !message.empty()) break;
    }
    // 2. OMP's "<status> <message> (type=<code>)".
    if (code.empty()) {
        for (const char* tag : {"(type=", "(code="}) {
            const size_t p = text.find(tag);
            if (p == std::string::npos) continue;
            const size_t s = p + std::strlen(tag);
            const size_t e = text.find(')', s);
            if (e == std::string::npos) continue;
            code = text.substr(s, e - s);
            if (message.empty()) {
                size_t m = 0;
                while (m < p && (std::isdigit((unsigned char)text[m]) || text[m] == ' ')) ++m;
                message = text.substr(m, p - m);
            }
            break;
        }
    }
    const std::string low = lower(text);
    if (status == 0) status = leadingStatus(low);
    const std::string lc = lower(code);

    if (lc == "demo_quota_exhausted" || lc == "demo_ai_daily_limit") {
        out.kind = ProviderStopKind::Quota;
    } else if (lc == "insufficient_quota" || lc == "insufficient_credits" || status == 402 ||
               has(low, "credit balance is too low") || has(low, "insufficient credits") ||
               has(low, "requires more credits")) {
        out.kind = ProviderStopKind::Credits;
    } else if (lc == "overloaded_error" || lc == "overloaded" || status == 529) {
        out.kind = ProviderStopKind::Overloaded;
    } else if (lc == "rate_limit_error" || lc == "rate_limit_exceeded" ||
               lc == "demo_ai_rate_limited" || status == 429) {
        out.kind = ProviderStopKind::RateLimit;
    } else if (lc == "authentication_error" || lc == "invalid_api_key" ||
               lc == "permission_error" || status == 401) {
        out.kind = ProviderStopKind::Auth;
    } else {
        return out;
    }

    const bool frontDoor = lc.rfind("demo_", 0) == 0 && !message.empty();
    switch (out.kind) {
        case ProviderStopKind::Quota:
            out.status = "AI allowance used up";
            out.pickModel = true;
            out.sentence = "This session's AI allowance is used up. Pick another model to keep going.";
            break;
        case ProviderStopKind::Credits:
            out.status = "Provider out of credits";
            out.pickModel = true;
            out.sentence = "The provider account is out of credits. Add credits with the provider, "
                           "or pick another model.";
            break;
        case ProviderStopKind::RateLimit:
            out.status = "Provider rate limit";
            out.pickModel = true;
            out.sentence = "The provider is limiting requests right now. Wait a moment and resend, "
                           "or pick another model.";
            break;
        case ProviderStopKind::Overloaded:
            out.status = "Provider overloaded";
            out.pickModel = true;
            out.sentence = "The model is overloaded right now. Resend in a moment, or pick another model.";
            break;
        case ProviderStopKind::Auth:
            out.status = "Provider sign-in needed";
            out.sentence = "The provider did not accept the sign-in. Sign in again in "
                           "Settings > AI > Accounts.";
            break;
        case ProviderStopKind::None: break;
    }
    if (frontDoor) out.sentence = asSentence(message);
    return out;
}

}  // namespace ui
