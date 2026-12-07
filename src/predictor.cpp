/*
 * SPDX-FileCopyrightText: 2026
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "predictor.h"
#include <algorithm>
#include <ctime>
#include <fstream>
#include <limits>
#include <system_error>
#include <tuple>

namespace fcitx {

namespace {

std::string_view trimView(std::string_view s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' ||
                          s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    return s;
}

std::pair<size_t, uint32_t> decodeUtf8At(std::string_view text, size_t pos) {
    if (pos >= text.size()) {
        return {0, 0};
    }
    const unsigned char b0 = static_cast<unsigned char>(text[pos]);
    if ((b0 & 0x80) == 0) {
        return {1, b0};
    }
    if ((b0 & 0xE0) == 0xC0 && pos + 1 < text.size()) {
        const uint32_t cp =
            ((b0 & 0x1F) << 6) |
            (static_cast<unsigned char>(text[pos + 1]) & 0x3F);
        return {2, cp};
    }
    if ((b0 & 0xF0) == 0xE0 && pos + 2 < text.size()) {
        const uint32_t cp =
            ((b0 & 0x0F) << 12) |
            ((static_cast<unsigned char>(text[pos + 1]) & 0x3F) << 6) |
            (static_cast<unsigned char>(text[pos + 2]) & 0x3F);
        return {3, cp};
    }
    if ((b0 & 0xF8) == 0xF0 && pos + 3 < text.size()) {
        const uint32_t cp =
            ((b0 & 0x07) << 18) |
            ((static_cast<unsigned char>(text[pos + 1]) & 0x3F) << 12) |
            ((static_cast<unsigned char>(text[pos + 2]) & 0x3F) << 6) |
            (static_cast<unsigned char>(text[pos + 3]) & 0x3F);
        return {4, cp};
    }
    return {1, b0};
}

bool isCjkIdeograph(uint32_t cp) {
    return (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x20000 && cp <= 0x2FA1F);
}

void mergeCandidates(std::vector<PredictionCandidate> &target,
                     const std::vector<PredictionCandidate> &incoming) {
    std::unordered_map<std::string, size_t> indexByText;
    indexByText.reserve(target.size());
    for (size_t i = 0; i < target.size(); ++i) {
        indexByText[target[i].text] = i;
    }
    for (const auto &cand : incoming) {
        auto it = indexByText.find(cand.text);
        if (it == indexByText.end()) {
            indexByText[cand.text] = target.size();
            target.push_back(cand);
        } else if (cand.score > target[it->second].score) {
            target[it->second].score = cand.score;
            target[it->second].source = cand.source;
        }
    }
}

void finalizeCandidates(std::vector<PredictionCandidate> &candidates,
                        size_t maxCandidates) {
    std::sort(candidates.begin(), candidates.end(),
              [](const PredictionCandidate &lhs,
                 const PredictionCandidate &rhs) {
                  if (lhs.score != rhs.score) {
                      return lhs.score > rhs.score;
                  }
                  return lhs.text < rhs.text;
              });
    if (candidates.size() > maxCandidates) {
        candidates.resize(maxCandidates);
    }
}

} // namespace

bool PredictionProvider::isPredictableText(std::string_view text) {
    size_t pos = 0;
    while (pos < text.size()) {
        const auto [len, cp] = decodeUtf8At(text, pos);
        if (len == 0) {
            break;
        }
        if (isCjkIdeograph(cp)) {
            return true;
        }
        pos += len;
    }
    return false;
}

std::vector<std::string>
PredictionProvider::splitUtf8Chars(std::string_view text) {
    std::vector<std::string> chars;
    size_t pos = 0;
    while (pos < text.size()) {
        const auto [len, cp] = decodeUtf8At(text, pos);
        (void)cp;
        if (len == 0) {
            break;
        }
        chars.emplace_back(text.substr(pos, len));
        pos += len;
    }
    return chars;
}

std::string PredictionProvider::utf8TailChars(std::string_view text,
                                              size_t maxChars) {
    if (maxChars == 0 || text.empty()) {
        return {};
    }
    auto chars = splitUtf8Chars(text);
    if (chars.size() <= maxChars) {
        return std::string(text);
    }
    std::string out;
    for (size_t i = chars.size() - maxChars; i < chars.size(); ++i) {
        out += chars[i];
    }
    return out;
}

bool LexiconPredictor::loadPhrases(const std::filesystem::path &path) {
    std::ifstream in(path);
    if (!in.is_open()) {
        return false;
    }
    return loadPhrasesStream(in);
}

bool LexiconPredictor::loadPhrasesStream(std::istream &in) {
    phrases_.clear();
    std::string rawLine;
    while (std::getline(in, rawLine)) {
        std::string_view line = trimView(rawLine);
        if (line.empty() || line.front() == '#') {
            continue;
        }
        const size_t sep = line.find_first_of(" \t");
        if (sep == std::string_view::npos) {
            continue;
        }
        std::string_view phrase = line.substr(0, sep);
        std::string_view freqView = trimView(line.substr(sep + 1));
        if (phrase.empty() || freqView.empty()) {
            continue;
        }
        uint32_t freq = 0;
        for (char ch : freqView) {
            if (ch < '0' || ch > '9') {
                freq = 0;
                break;
            }
            freq = freq * 10 + static_cast<uint32_t>(ch - '0');
        }
        if (freq == 0) {
            continue;
        }
        phrases_.push_back(PhraseEntry{std::string(phrase), freq});
    }

    auto cmp = [](const PhraseEntry &lhs, const PhraseEntry &rhs) {
        return lhs.phrase < rhs.phrase;
    };
    if (!std::is_sorted(phrases_.begin(), phrases_.end(), cmp)) {
        std::sort(phrases_.begin(), phrases_.end(), cmp);
    }
    return !phrases_.empty();
}

void LexiconPredictor::setUserHistoryPath(const std::filesystem::path &path) {
    userHistoryPath_ = path;
}

bool LexiconPredictor::loadUserHistory(const std::filesystem::path &path) {
    setUserHistoryPath(path);
    std::ifstream in(path);
    if (!in.is_open()) {
        return false;
    }
    return loadUserHistoryStream(in);
}

bool LexiconPredictor::loadUserHistoryStream(std::istream &in) {
    userHistory_.clear();
    dirty_ = false;

    std::string rawLine;
    while (std::getline(in, rawLine)) {
        std::string_view line = trimView(rawLine);
        if (line.empty() || line.front() == '#') {
            continue;
        }
        const size_t t1 = line.find('\t');
        if (t1 == std::string_view::npos) {
            continue;
        }
        const size_t t2 = line.find('\t', t1 + 1);
        if (t2 == std::string_view::npos) {
            continue;
        }
        const size_t t3 = line.find('\t', t2 + 1);

        std::string_view ctx = line.substr(0, t1);
        std::string_view next = line.substr(t1 + 1, t2 - t1 - 1);
        std::string_view countView =
            (t3 == std::string_view::npos)
                ? line.substr(t2 + 1)
                : line.substr(t2 + 1, t3 - t2 - 1);
        std::string_view tsView = (t3 == std::string_view::npos)
                                      ? std::string_view{}
                                      : line.substr(t3 + 1);
        if (ctx.empty() || next.empty() || countView.empty()) {
            continue;
        }

        uint32_t count = 0;
        for (char ch : countView) {
            if (ch < '0' || ch > '9') {
                count = 0;
                break;
            }
            count = count * 10 + static_cast<uint32_t>(ch - '0');
        }
        if (count == 0) {
            continue;
        }

        uint64_t ts = 0;
        for (char ch : tsView) {
            if (ch < '0' || ch > '9') {
                ts = 0;
                break;
            }
            ts = ts * 10 + static_cast<uint64_t>(ch - '0');
        }

        auto &entry = userHistory_[std::string(ctx)][std::string(next)];
        entry.count = std::max(entry.count, count);
        entry.lastTimestamp = std::max(entry.lastTimestamp, ts);
    }
    return true;
}

size_t LexiconPredictor::userHistoryEntryCount() const {
    size_t total = 0;
    for (const auto &[ctx, targets] : userHistory_) {
        (void)ctx;
        total += targets.size();
    }
    return total;
}

std::vector<PredictionCandidate>
LexiconPredictor::predict(const PredictionContext &context) const {
    if (context.recentText.empty() || context.maxCandidates == 0) {
        return {};
    }

    const auto chars = splitUtf8Chars(context.recentText);
    if (chars.empty()) {
        return {};
    }

    const size_t maxCtxLen = std::min<size_t>(chars.size(), 3);
    std::unordered_map<std::string, PredictionCandidate> merged;

    auto addScore = [&merged](const std::string &text, double score,
                              PredictionSource source) {
        auto it = merged.find(text);
        if (it == merged.end()) {
            merged.emplace(text, PredictionCandidate{text, score, source});
        } else if (score > it->second.score) {
            it->second.score = score;
            it->second.source = source;
        }
    };

    for (size_t ctxLen = maxCtxLen; ctxLen >= 1; --ctxLen) {
        std::string prefix;
        for (size_t i = chars.size() - ctxLen; i < chars.size(); ++i) {
            prefix += chars[i];
        }

        if (auto histIt = userHistory_.find(prefix);
            histIt != userHistory_.end()) {
            for (const auto &[nextText, entry] : histIt->second) {
                const double recencyBonus =
                    static_cast<double>(entry.lastTimestamp % 1000000ULL) *
                    1e-3;
                // Wait for a repeated pair (count >= 2) before overriding
                // high-frequency static lexicon entries, so one-off typos or
                // incidental transitions don't displace "我們" immediately.
                const double score =
                    entry.count >= 2
                        ? (1e9 + static_cast<double>(ctxLen) * 1e7 +
                           static_cast<double>(entry.count) * 1e4 +
                           recencyBonus)
                        : (static_cast<double>(ctxLen) * 1e7 + 500.0 +
                           recencyBonus);
                addScore(nextText, score, PredictionSource::UserHistory);
            }
        }

        if (!phrases_.empty()) {
            auto lower = std::lower_bound(
                phrases_.begin(), phrases_.end(), prefix,
                [](const PhraseEntry &entry, const std::string &target) {
                    return entry.phrase < target;
                });
            for (auto it = lower; it != phrases_.end(); ++it) {
                if (!it->phrase.starts_with(prefix)) {
                    break;
                }
                if (it->phrase.size() > prefix.size()) {
                    const double score = static_cast<double>(ctxLen) * 1e7 +
                                         static_cast<double>(it->freq);
                    addScore(it->phrase.substr(prefix.size()), score,
                             PredictionSource::StaticLexicon);
                }
            }
        }
    }

    std::vector<PredictionCandidate> out;
    out.reserve(merged.size());
    for (auto &[text, cand] : merged) {
        (void)text;
        out.push_back(std::move(cand));
    }
    finalizeCandidates(out, context.maxCandidates);
    return out;
}

void LexiconPredictor::learn(const PredictionContext &prevContext,
                             std::string_view committed) {
    if (prevContext.recentText.empty() || committed.empty() ||
        committed.find_first_of("\t\r\n") != std::string_view::npos) {
        return;
    }
    if (!isPredictableText(prevContext.recentText) ||
        !isPredictableText(committed)) {
        return;
    }
    if (splitUtf8Chars(committed).size() > 12) {
        return;
    }

    const auto prevChars = splitUtf8Chars(prevContext.recentText);
    const uint64_t ts = static_cast<uint64_t>(std::time(nullptr));
    const std::string committedStr(committed);

    const size_t maxCtxLen = std::min<size_t>(prevChars.size(), 2);
    for (size_t ctxLen = 1; ctxLen <= maxCtxLen; ++ctxLen) {
        std::string prefix;
        for (size_t i = prevChars.size() - ctxLen; i < prevChars.size(); ++i) {
            prefix += prevChars[i];
        }
        auto &entry = userHistory_[prefix][committedStr];
        if (entry.count < std::numeric_limits<uint32_t>::max()) {
            ++entry.count;
        }
        entry.lastTimestamp = ts;
    }
    dirty_ = true;
}

bool LexiconPredictor::save() {
    if (!dirty_ || userHistoryPath_.empty()) {
        return true;
    }

    struct FlatEntry {
        std::string ctx;
        std::string next;
        uint32_t count;
        uint64_t lastTimestamp;
    };

    std::vector<FlatEntry> flat;
    flat.reserve(userHistoryEntryCount());
    for (const auto &[ctx, targets] : userHistory_) {
        for (const auto &[next, entry] : targets) {
            flat.push_back(
                FlatEntry{ctx, next, entry.count, entry.lastTimestamp});
        }
    }

    if (flat.size() > kMaxUserHistoryEntries) {
        std::sort(flat.begin(), flat.end(),
                  [](const FlatEntry &lhs, const FlatEntry &rhs) {
                      return std::tie(lhs.count, lhs.lastTimestamp) >
                             std::tie(rhs.count, rhs.lastTimestamp);
                  });
        flat.resize(kMaxUserHistoryEntries);
        userHistory_.clear();
        for (const auto &item : flat) {
            userHistory_[item.ctx][item.next] =
                HistoryEntry{item.count, item.lastTimestamp};
        }
    }

    std::error_code ec;
    std::filesystem::create_directories(userHistoryPath_.parent_path(), ec);
    if (ec) {
        return false;
    }

    const std::filesystem::path tmpPath =
        userHistoryPath_.string() + ".tmp";
    {
        std::ofstream out(tmpPath, std::ios::out | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        out << "# fcitx5-boshiamy user prediction history (context\\tnext\\tcount\\ttimestamp)\n";
        for (const auto &item : flat) {
            out << item.ctx << '\t' << item.next << '\t' << item.count << '\t'
                << item.lastTimestamp << '\n';
        }
        out.flush();
        if (!out.good()) {
            return false;
        }
    }

    std::filesystem::rename(tmpPath, userHistoryPath_, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    dirty_ = false;
    return true;
}

void CompositePredictor::addProvider(
    std::unique_ptr<PredictionProvider> provider) {
    if (provider) {
        providers_.push_back(std::move(provider));
    }
}

std::vector<PredictionCandidate>
CompositePredictor::predict(const PredictionContext &context) const {
    if (context.maxCandidates == 0) {
        return {};
    }
    std::vector<PredictionCandidate> merged;
    for (const auto &provider : providers_) {
        if (!provider->isAvailable()) {
            continue;
        }
        mergeCandidates(merged, provider->predict(context));
    }
    finalizeCandidates(merged, context.maxCandidates);
    return merged;
}

void CompositePredictor::learn(const PredictionContext &prevContext,
                               std::string_view committed) {
    for (const auto &provider : providers_) {
        provider->learn(prevContext, committed);
    }
}

bool CompositePredictor::save() {
    bool ok = true;
    for (const auto &provider : providers_) {
        if (!provider->save()) {
            ok = false;
        }
    }
    return ok;
}

} // namespace fcitx
