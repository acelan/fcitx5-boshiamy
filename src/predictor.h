/*
 * SPDX-FileCopyrightText: 2026
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef _FCITX5_BOSHIAMY_PREDICTOR_H_
#define _FCITX5_BOSHIAMY_PREDICTOR_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <istream>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fcitx {

enum class PredictionSource : uint8_t {
    UserHistory,
    StaticLexicon,
    LocalAI,
};

struct PredictionContext {
    std::string recentText;
    std::string surroundingBefore;
    size_t maxCandidates = 27;
};

struct PredictionCandidate {
    std::string text;
    double score = 0.0;
    PredictionSource source = PredictionSource::StaticLexicon;
};

/**
 * Abstract prediction backend interface.
 *
 * Designed so a future local lightweight AI / SLM backend (e.g. ONNX Runtime
 * or llama.cpp) can be registered with CompositePredictor without changing
 * BoshiamyEngine or BoshiamyState.
 */
class PredictionProvider {
public:
    virtual ~PredictionProvider() = default;

    virtual std::string_view name() const = 0;
    virtual bool isAvailable() const = 0;
    virtual std::vector<PredictionCandidate>
    predict(const PredictionContext &context) const = 0;
    virtual void learn(const PredictionContext &prevContext,
                       std::string_view committed) {
        (void)prevContext;
        (void)committed;
    }
    virtual bool save() { return true; }

    static bool isPredictableText(std::string_view text);
    static std::vector<std::string> splitUtf8Chars(std::string_view text);
    static std::string utf8TailChars(std::string_view text, size_t maxChars);
};

class LexiconPredictor final : public PredictionProvider {
public:
    std::string_view name() const override { return "lexicon"; }
    bool isAvailable() const override {
        return !phrases_.empty() || !userHistory_.empty();
    }

    bool loadPhrases(const std::filesystem::path &path);
    bool loadPhrasesStream(std::istream &in);

    void setUserHistoryPath(const std::filesystem::path &path);
    bool loadUserHistory(const std::filesystem::path &path);
    bool loadUserHistoryStream(std::istream &in);

    std::vector<PredictionCandidate>
    predict(const PredictionContext &context) const override;
    void learn(const PredictionContext &prevContext,
               std::string_view committed) override;
    bool save() override;

    size_t phraseCount() const { return phrases_.size(); }
    size_t userHistoryEntryCount() const;

private:
    struct PhraseEntry {
        std::string phrase;
        uint32_t freq = 0;
    };

    struct HistoryEntry {
        uint32_t count = 0;
        uint64_t lastTimestamp = 0;
    };

    static constexpr size_t kMaxUserHistoryEntries = 10000;

    std::vector<PhraseEntry> phrases_;
    std::filesystem::path userHistoryPath_;
    std::unordered_map<std::string,
                       std::unordered_map<std::string, HistoryEntry>>
        userHistory_;
    bool dirty_ = false;
};

class CompositePredictor {
public:
    void addProvider(std::unique_ptr<PredictionProvider> provider);
    std::vector<PredictionCandidate>
    predict(const PredictionContext &context) const;
    void learn(const PredictionContext &prevContext,
               std::string_view committed);
    bool save();
    bool hasProviders() const { return !providers_.empty(); }

private:
    std::vector<std::unique_ptr<PredictionProvider>> providers_;
};

} // namespace fcitx

#endif // _FCITX5_BOSHIAMY_PREDICTOR_H_
