#include "explorer/policy/navigation_policy.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace explorer::policy {

namespace {

std::string percentEncodeQuery(std::string_view s) {
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

bool isPrivateIpv4Host(std::string_view host) {
    unsigned int parts[4]{};
    size_t idx = 0;
    size_t pos = 0;
    while (idx < 4 && pos < host.size()) {
        size_t dot = host.find('.', pos);
        std::string_view seg = (dot == std::string_view::npos) ? host.substr(pos) : host.substr(pos, dot - pos);
        if (seg.empty() || seg.size() > 3) return false;
        unsigned int val = 0;
        for (unsigned char c : seg) {
            if (!std::isdigit(c)) return false;
            val = val * 10 + static_cast<unsigned int>(c - '0');
        }
        if (val > 255) return false;
        parts[idx++] = val;
        if (dot == std::string_view::npos) {
            pos = host.size();
            break;
        }
        pos = dot + 1;
    }
    if (idx != 4 || pos != host.size()) return false;
    return parts[0] == 127 || parts[0] == 10 ||
           (parts[0] == 192 && parts[1] == 168) ||
           (parts[0] == 172 && parts[1] >= 16 && parts[1] <= 31);
}

bool looksLikeNavigableHost(std::string_view host) {
    if (host.empty() || host.front() == '.' || host.back() == '.') return false;
    if (host.find("..") != std::string_view::npos) return false;
    auto dot = host.find('.');
    if (dot == std::string_view::npos) return false;

    bool any_alpha = false;
    int dot_count = 0;
    for (unsigned char c : host) {
        if (c == '.') {
            ++dot_count;
        } else if (std::isalpha(c)) {
            any_alpha = true;
        } else if (!std::isdigit(c) && c != '-') {
            return false;
        }
    }
    // Purely numeric with dots (e.g. "3.14") is a search query unless it's a 4-octet IPv4 address.
    if (!any_alpha) {
        if (dot_count != 3) return false;
        size_t pos = 0;
        for (int i = 0; i < 4; ++i) {
            size_t next = host.find('.', pos);
            std::string_view seg = (next == std::string_view::npos) ? host.substr(pos) : host.substr(pos, next - pos);
            if (seg.empty() || seg.size() > 3) return false;
            unsigned int val = 0;
            for (unsigned char c : seg) {
                if (!std::isdigit(c)) return false;
                val = val * 10 + static_cast<unsigned int>(c - '0');
            }
            if (val > 255) return false;
            pos = (next == std::string_view::npos) ? host.size() : next + 1;
        }
        return true;
    }
    // Require a plausible TLD after the last dot (at least 2 alpha chars, e.g. .com, .in, .io, .dev).
    std::string_view tld = host.substr(host.rfind('.') + 1);
    if (tld.size() < 2) return false;
    for (unsigned char c : tld) {
        if (!std::isalpha(c)) return false;
    }
    return true;
}

}  // namespace

std::string normalizeOmnibarInput(std::string_view raw) {
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front()))) raw.remove_prefix(1);
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back()))) raw.remove_suffix(1);
    if (raw.empty()) return kHomeUrl;

    std::string s(raw);
    if (s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0 ||
        s.rfind("file://", 0) == 0 || s.rfind("about:", 0) == 0 ||
        s.rfind("chrome://", 0) == 0 || s.rfind("explorer://", 0) == 0 ||
        s.rfind("data:", 0) == 0) {
        return s;
    }

    bool has_space = std::any_of(s.begin(), s.end(), [](unsigned char c) { return std::isspace(c); });
    if (!has_space) {
        std::string_view sv(s);
        auto path_pos = sv.find_first_of("/?#");
        std::string_view authority = (path_pos == std::string_view::npos) ? sv : sv.substr(0, path_pos);
        std::string_view host = authority;
        if (!authority.empty() && authority.front() == '[') {
            auto rb = authority.find(']');
            if (rb != std::string_view::npos) {
                host = authority.substr(0, rb + 1);
            }
        } else if (auto colon = authority.rfind(':'); colon != std::string_view::npos) {
            std::string_view port = authority.substr(colon + 1);
            bool all_digits = !port.empty() && port.size() <= 5 &&
                              std::all_of(port.begin(), port.end(), [](unsigned char c) { return std::isdigit(c); });
            if (all_digits) {
                host = authority.substr(0, colon);
            }
        }
        if (host == "localhost" || host == "[::1]" || isPrivateIpv4Host(host)) {
            return "http://" + s;
        }
        if (looksLikeNavigableHost(host)) {
            return "https://" + s;
        }
    }

    // Default search engine: Google
    return "https://www.google.com/search?q=" + percentEncodeQuery(s);
}

bool isSecureWebOrigin(std::string_view url_or_origin) {
    while (!url_or_origin.empty() && std::isspace(static_cast<unsigned char>(url_or_origin.front()))) {
        url_or_origin.remove_prefix(1);
    }
    while (!url_or_origin.empty() && std::isspace(static_cast<unsigned char>(url_or_origin.back()))) {
        url_or_origin.remove_suffix(1);
    }
    std::string s(url_or_origin);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    auto is_host_boundary = [](const std::string& str, size_t pos) {
        if (pos >= str.size()) return true;
        char c = str[pos];
        return c == ':' || c == '/' || c == '?' || c == '#';
    };

    if (s.rfind("https://", 0) == 0) {
        return s.size() > 8 && !is_host_boundary(s, 8);
    }
    if (s.rfind("http://localhost", 0) == 0 && is_host_boundary(s, 16)) {
        return true;
    }
    if (s.rfind("http://127.0.0.1", 0) == 0 && is_host_boundary(s, 16)) {
        return true;
    }
    return false;
}

double zoomFactorToCefLevel(double factor) {
    if (factor <= 0.1) factor = 0.1;
    return std::log(factor) / std::log(1.2);
}

double cefLevelToZoomFactor(double level) {
    return std::pow(1.2, level);
}

}  // namespace explorer::policy
