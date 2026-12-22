#pragma once

#include <algorithm>
#include <cctype>
#include <string>

namespace pipensx::ui::storefront {

inline std::string lowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

inline std::string trimSpaces(const std::string& s) {
    size_t start = 0;
    while (start < s.size() &&
           std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

inline bool isAllUpperAcronym(const std::string& s) {
    if (s.size() < 2 || s.size() > 6)
        return false;
    bool hasAlpha = false;
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') {
            hasAlpha = true;
        } else if (c >= '0' && c <= '9') {
            continue;
        } else {
            return false;
        }
    }
    return hasAlpha;
}

inline bool isNoisePlusSuffix(const std::string& suffix) {
    const std::string low = lowerAscii(trimSpaces(suffix));
    if (low.empty())
        return false;
    if (low[0] == '[' || low[0] == '(')
        return true;
    const size_t digits = low.find_first_not_of("0123456789");
    if (digits > 0 && digits != std::string::npos) {
        const auto rest = trimSpaces(low.substr(digits));
        if (rest == "dlc" || rest == "dlcs" || rest.rfind("dlc ", 0) == 0)
            return true;
    }
    static const char* const kPrefixes[] = {
        "update",
        "upd",
        "dlc",
        "patch",
        "expansion",
        "season pass",
        "booster course",
        "all dlc",
        "bonus",
        "the master trials",
        "champions ballad",
        "the champions",
        "bundle",
        "pack",
        "build ",
        "ver.",
        "ver ",
    };
    for (const char* prefix : kPrefixes) {
        if (low.rfind(prefix, 0) == 0)
            return true;
    }
    if (low.size() >= 2 && low[0] == 'v' &&
        std::isdigit(static_cast<unsigned char>(low[1]))) {
        return true;
    }
    return false;
}

// Strips noisy release tags such as [NSP], [NSZ], [RUS/Multi10], short
// acronym parens like (BOTW)/(EUR), and trailing DLC/update bundles while
// preserving legitimate titles such as "Super Mario 3D World + Bowser's Fury".
inline std::string cleanStorefrontGameTitle(const std::string& raw) {
    if (raw.empty())
        return raw;

    std::string out;
    out.reserve(raw.size());

    size_t i = 0;
    while (i < raw.size()) {
        const char c = raw[i];
        if (c == '[') {
            const size_t close = raw.find(']', i + 1);
            if (close != std::string::npos) {
                i = close + 1;
                if (!out.empty() && out.back() != ' ')
                    out.push_back(' ');
                continue;
            }
        }
        if (c == '(') {
            const size_t close = raw.find(')', i + 1);
            if (close != std::string::npos) {
                const std::string inside = raw.substr(i + 1, close - i - 1);
                if (isAllUpperAcronym(trimSpaces(inside))) {
                    i = close + 1;
                    if (!out.empty() && out.back() != ' ')
                        out.push_back(' ');
                    continue;
                }
            }
        }
        out.push_back(c);
        ++i;
    }

    // Collapse repeated spaces and trim before checking trailing " + " suffixes.
    std::string collapsed;
    collapsed.reserve(out.size());
    bool prevSpace = false;
    for (char ch : out) {
        const bool isSp = std::isspace(static_cast<unsigned char>(ch)) != 0;
        if (isSp) {
            if (!collapsed.empty() && !prevSpace)
                collapsed.push_back(' ');
        } else {
            collapsed.push_back(ch);
        }
        prevSpace = isSp;
    }
    collapsed = trimSpaces(collapsed);

    size_t plusPos = collapsed.find(" + ");
    while (plusPos != std::string::npos) {
        const std::string suffix = collapsed.substr(plusPos + 3);
        if (plusPos > 0 && isNoisePlusSuffix(suffix)) {
            collapsed = trimSpaces(collapsed.substr(0, plusPos));
            break;
        }
        plusPos = collapsed.find(" + ", plusPos + 3);
    }

    while (!collapsed.empty() &&
           (collapsed.back() == '-' || collapsed.back() == '/' ||
            collapsed.back() == ':' || collapsed.back() == ',' ||
            std::isspace(static_cast<unsigned char>(collapsed.back())))) {
        collapsed.pop_back();
    }

    return collapsed.empty() ? raw : collapsed;
}

} // namespace pipensx::ui::storefront
