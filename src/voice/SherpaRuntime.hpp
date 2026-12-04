#pragma once

#include <cstdint>
#include <string>

namespace blitzdj::sherpa
{
    extern "C"
    {
        struct VitsModelConfig
        {
            const char* model;
            const char* lexicon;
            const char* tokens;
            const char* data_dir;
            float noise_scale;
            float noise_scale_w;
            float length_scale;
            const char* dict_dir;
        };

        struct MatchaModelConfig
        {
            const char* acoustic_model;
            const char* vocoder;
            const char* lexicon;
            const char* tokens;
            const char* data_dir;
            float noise_scale;
            float length_scale;
            const char* dict_dir;
        };

        struct KokoroModelConfig
        {
            const char* model;
            const char* voices;
            const char* tokens;
            const char* data_dir;
            float length_scale;
            const char* dict_dir;
            const char* lexicon;
            const char* lang;
        };

        struct KittenModelConfig
        {
            const char* model;
            const char* voices;
            const char* tokens;
            const char* data_dir;
            float length_scale;
        };

        struct ZipvoiceModelConfig
        {
            const char* tokens;
            const char* encoder;
            const char* decoder;
            const char* vocoder;
            const char* data_dir;
            const char* lexicon;
            float feat_scale;
            float t_shift;
            float target_rms;
            float guidance_scale;
        };

        struct PocketModelConfig
        {
            const char* lm_flow;
            const char* lm_main;
            const char* encoder;
            const char* decoder;
            const char* text_conditioner;
            const char* vocab_json;
            const char* token_scores_json;
            std::int32_t voice_embedding_cache_capacity;
        };

        struct SupertonicModelConfig
        {
            const char* duration_predictor;
            const char* text_encoder;
            const char* vector_estimator;
            const char* vocoder;
            const char* tts_json;
            const char* unicode_indexer;
            const char* voice_style;
        };

        struct ModelConfig
        {
            VitsModelConfig vits;
            std::int32_t num_threads;
            std::int32_t debug;
            const char* provider;
            MatchaModelConfig matcha;
            KokoroModelConfig kokoro;
            KittenModelConfig kitten;
            ZipvoiceModelConfig zipvoice;
            PocketModelConfig pocket;
            SupertonicModelConfig supertonic;
        };

        struct TtsConfig
        {
            ModelConfig model;
            const char* rule_fsts;
            std::int32_t max_num_sentences;
            const char* rule_fars;
            float silence_scale;
        };

        struct GeneratedAudio
        {
            const float* samples;
            std::int32_t n;
            std::int32_t sample_rate;
        };

        struct OfflineTts;
    }

    struct Api
    {
        const OfflineTts* (*create)(const TtsConfig*);
        void (*destroy)(const OfflineTts*);
        const GeneratedAudio* (*generate)(const OfflineTts*, const char*, std::int32_t, float);
        void (*destroyAudio)(const GeneratedAudio*);
        std::int32_t (*sampleRate)(const OfflineTts*);
    };

    const Api* api();

    std::string loadError();
}
