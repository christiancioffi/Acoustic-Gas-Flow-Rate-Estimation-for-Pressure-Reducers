#include "inference.h"
#include "esp_task_wdt.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <algorithm>
#include <cmath>
#include <cstring>

#include "XGBoost_42.h"   // double score(double *input);  (definita nell'header: includerlo UNA sola volta, solo qui)
#include "MelSpectrogram.h"
#include "Logger.h"

#define SAMPLE_RATE_HZ 16000
#define OFFSET_TO_CUT 1.0   // secondi da rimuovere all'inizio dell'audio
#define FRAME_SIZE 2048
#define HOP_SIZE 512
#define N_MELS 128

#define MODEL_NAME "XGBoost"

#define DEBUG_MODE 1

#define LOG_TAG "INFERENCE"

static void set_watchdog_timeout(uint32_t timeout_ms) {
    esp_task_wdt_config_t twdt_config = {
        .timeout_ms = timeout_ms,
        .idle_core_mask = (1 << portNUM_PROCESSORS) - 1,
        .trigger_panic = true,
    };
    esp_task_wdt_reconfigure(&twdt_config);
}

// ---------------------------------------------------------------------------
// FASE 1: preprocessing audio -> spettrogramma Mel.
// Non dipende dal modello: va eseguita una sola volta per ciclo di misura.
// ---------------------------------------------------------------------------
MelSpectrogram compute_spectrogram_from_audio(int32_t* pcm_buffer, size_t total_samples) {

    if (DEBUG_MODE) {
        float min_val_f = pcm_buffer[0];
        float max_val_f = pcm_buffer[0];
        for (size_t i = 0; i < total_samples; i++) {
            if (pcm_buffer[i] < min_val_f) min_val_f = pcm_buffer[i];
            if (pcm_buffer[i] > max_val_f) max_val_f = pcm_buffer[i];
        }
        Logger::instance().info(LOG_TAG, "PCM_BUFFER: Min: %.8f, Max: %.8f\n", min_val_f, max_val_f);
    }

    // 1. Converti in float per il processamento Mel
    float* audio_buffer = (float*)heap_caps_calloc(total_samples, sizeof(float), MALLOC_CAP_SPIRAM);
    if (audio_buffer == nullptr) {
        Logger::instance().error(LOG_TAG, "Allocation of audio_buffer failed");
        return MelSpectrogram();
    }

    for (size_t i = 0; i < total_samples; i++) {
        audio_buffer[i] = pcm_buffer[i] / 2147483648.0f; // Normalizzazione [-1, 1], il valore in questione è 2^31
    }

    if (DEBUG_MODE) {
        float min_val_f = audio_buffer[0];
        float max_val_f = audio_buffer[0];
        for (size_t i = 0; i < total_samples; i++) {
            if (audio_buffer[i] < min_val_f) min_val_f = audio_buffer[i];
            if (audio_buffer[i] > max_val_f) max_val_f = audio_buffer[i];
        }
        Logger::instance().info(LOG_TAG, "AUDIO_BUFFER: Min: %.8f, Max: %.8f\n", min_val_f, max_val_f);
    }

    Logger::instance().info(LOG_TAG, "Audio preprocessing: DC offset removal and trimming...\n");

    // Rimozione del DC offset (sottrazione della media del segnale)
    double sum = 0.0;
    for (size_t i = 0; i < total_samples; i++) {
        sum += audio_buffer[i];
    }
    const float dc_offset = (float)(sum / (double)total_samples);
    for (size_t i = 0; i < total_samples; i++) {
        audio_buffer[i] -= dc_offset;
    }

    if (DEBUG_MODE) {
        float min_val_f = audio_buffer[0];
        float max_val_f = audio_buffer[0];
        for (size_t i = 0; i < total_samples; i++) {
            if (audio_buffer[i] < min_val_f) min_val_f = audio_buffer[i];
            if (audio_buffer[i] > max_val_f) max_val_f = audio_buffer[i];
        }
        Logger::instance().info(LOG_TAG, "AUDIO AFTER DC OFFSET REMOVAL (offset: %.8f): Min: %.8f, Max: %.8f\n", dc_offset, min_val_f, max_val_f);
    }

    //-----------------TAGLIO-------------------

    int trim_samples = OFFSET_TO_CUT * SAMPLE_RATE_HZ;
    int total_samples_after_cut = (int)total_samples - trim_samples;

    if (total_samples_after_cut <= 0) {
        Logger::instance().error(LOG_TAG, "total_samples_after_cut <= 0, audio troppo corto per il trimming configurato");
        heap_caps_free(audio_buffer);
        return MelSpectrogram();
    }

    float* preprocessed_audio_buffer = (float*)heap_caps_calloc(total_samples_after_cut, sizeof(float), MALLOC_CAP_SPIRAM);
    if (preprocessed_audio_buffer == nullptr) {
        Logger::instance().error(LOG_TAG, "Allocation of preprocessed_audio_buffer failed");
        heap_caps_free(audio_buffer);
        return MelSpectrogram();
    }

    memcpy(preprocessed_audio_buffer, &audio_buffer[trim_samples], total_samples_after_cut * sizeof(float));

    heap_caps_free(audio_buffer);
    audio_buffer = nullptr;

    if (DEBUG_MODE) {
        float min_val_f = preprocessed_audio_buffer[0];
        float max_val_f = preprocessed_audio_buffer[0];
        for (size_t i = 0; i < total_samples_after_cut; i++) {
            if (preprocessed_audio_buffer[i] < min_val_f) min_val_f = preprocessed_audio_buffer[i];
            if (preprocessed_audio_buffer[i] > max_val_f) max_val_f = preprocessed_audio_buffer[i];
        }
        Logger::instance().info(LOG_TAG, "AUDIO AFTER PREPROCESSING: Min: %.8f, Max: %.8f\n", min_val_f, max_val_f);
    }

    Logger::instance().info(LOG_TAG, "Audio preprocessing completed. Total samples after preprocessing: %d\n", total_samples_after_cut);

    set_watchdog_timeout(15000);

    //-----------------SPETTROGRAMMA-------------------

    Logger::instance().info(LOG_TAG, "Calculating spectrogram...\n");

    MelSpectrogram mel_spectrogram = calculate_mel_spectrogram(preprocessed_audio_buffer, total_samples_after_cut, FRAME_SIZE, HOP_SIZE, N_MELS);

    set_watchdog_timeout(5000);

    heap_caps_free(preprocessed_audio_buffer);
    preprocessed_audio_buffer = nullptr;

    if (mel_spectrogram.data == nullptr) {
        Logger::instance().error(LOG_TAG, "Error in Mel Spectrogram calculation");
        return mel_spectrogram; // data == nullptr, nulla da liberare
    }

    if (DEBUG_MODE) {
        float min_val_f = mel_spectrogram.data[0];
        float max_val_f = mel_spectrogram.data[0];
        for (size_t i = 0; i < (size_t)N_MELS * mel_spectrogram.n_frames; i++) {
            if (mel_spectrogram.data[i] < min_val_f) min_val_f = mel_spectrogram.data[i];
            if (mel_spectrogram.data[i] > max_val_f) max_val_f = mel_spectrogram.data[i];
        }
        Logger::instance().info(LOG_TAG, "SPECTROGRAM: Min: %.8f, Max: %.8f\n", min_val_f, max_val_f);
    }

    return mel_spectrogram;
}

// ---------------------------------------------------------------------------
// FEATURE PER XGBOOST (uso interno).
// Dallo spettrogramma mel (dB, una riga per banda: data[banda * n_frames + frame]) calcola le stesse statistiche
// di extract_stats() del notebook di feature extraction (np.mean, np.std con ddof=0, np.min, np.percentile con
// interpolazione lineare, mean(|diff|)), ma solo per le 48 bande e le statistiche che il modello usa.
// L'ordine di out[] e' quello di features_used.csv (cioe' quello di input[] atteso da score()).
// ---------------------------------------------------------------------------
enum FeatStat { ST_MEAN = 0, ST_STD = 1, ST_MIN = 2, ST_Q1 = 3, ST_MEDIAN = 4, ST_Q3 = 5, ST_DELTA_MEAN = 6, N_STATS = 7 };

#define XGB_N_FEATURES   126
#define XGB_N_USED_BANDS 48

// Indici delle bande mel usate (ordine crescente)
static const uint8_t kUsedBands[XGB_N_USED_BANDS] = {
    1, 2, 3, 5, 6, 9, 10, 11, 29, 30, 34, 35, 36, 37, 48, 54,
    55, 56, 59, 64, 65, 71, 72, 73, 76, 78, 79, 80, 81, 82, 86, 92,
    94, 95, 96, 98, 101, 103, 105, 106, 113, 117, 118, 119, 120, 121, 123, 124
};
// Per la feature j (= input[j] di score()): indice in kUsedBands della sua banda
static const uint8_t kFeatBand[XGB_N_FEATURES] = {
    0, 1, 1, 1, 2, 2, 3, 4, 4, 4, 4, 5, 5, 5, 5, 6,
    6, 6, 6, 7, 7, 7, 7, 8, 9, 9, 10, 11, 12, 13, 14, 15,
    15, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18, 19, 20, 21, 21,
    21, 21, 21, 22, 22, 23, 24, 24, 24, 24, 25, 25, 26, 26, 26, 26,
    27, 27, 28, 28, 29, 30, 30, 30, 30, 30, 31, 31, 32, 32, 33, 33,
    33, 33, 33, 34, 34, 34, 34, 35, 35, 36, 37, 38, 38, 38, 39, 39,
    40, 41, 42, 42, 42, 42, 42, 43, 43, 43, 43, 44, 44, 44, 44, 45,
    45, 45, 45, 45, 46, 46, 46, 46, 46, 47, 47, 47, 47, 47
};
// Per la feature j: statistica (0=mean, 1=std, 2=min, 3=q1, 4=median, 5=q3, 6=delta_mean)
static const uint8_t kFeatStat[XGB_N_FEATURES] = {
    5, 3, 4, 5, 3, 5, 4, 0, 3, 4, 5, 0, 3, 4, 5, 0,
    3, 4, 5, 0, 2, 3, 5, 3, 3, 4, 3, 3, 4, 5, 3, 3,
    4, 0, 2, 3, 4, 5, 0, 2, 3, 4, 5, 0, 4, 3, 0, 2,
    3, 4, 5, 3, 4, 4, 0, 3, 4, 5, 0, 4, 0, 3, 4, 5,
    3, 4, 3, 4, 4, 0, 1, 3, 4, 6, 0, 5, 3, 4, 0, 2,
    3, 4, 5, 0, 3, 4, 5, 0, 5, 5, 4, 3, 4, 5, 3, 5,
    5, 5, 0, 2, 3, 4, 5, 0, 2, 3, 4, 0, 3, 4, 5, 0,
    2, 3, 4, 5, 0, 2, 3, 4, 5, 0, 2, 3, 4, 5
};

static float percentile_linear(const float* sorted, int n, float q) {   // np.percentile (interpolazione lineare)
    const float pos = (float)(n - 1) * q / 100.0f;
    const int lo = (int)pos;
    const int hi = (lo + 1 < n) ? lo + 1 : lo;
    return sorted[lo] + (sorted[hi] - sorted[lo]) * (pos - (float)lo);
}

// Ritorna false se lo spettrogramma non e' utilizzabile (troppo poche bande/frame) o se manca memoria.
static bool compute_xgboost_features(const MelSpectrogram& spectrogram, double* out) {
    const int n_frames = spectrogram.n_frames;
    if (spectrogram.data == nullptr || n_frames < 2 || spectrogram.n_mels <= (int)kUsedBands[XGB_N_USED_BANDS - 1]) {
        Logger::instance().error(LOG_TAG, "Spettrogramma non valido per le feature XGBoost (n_mels=%d, n_frames=%d)", spectrogram.n_mels, n_frames);
        return false;
    }

    float* sorted = (float*)heap_caps_malloc(n_frames * sizeof(float), MALLOC_CAP_8BIT);
    if (sorted == nullptr) {
        Logger::instance().error(LOG_TAG, "Allocation of sorted buffer failed");
        return false;
    }

    // Statistiche richieste per ciascuna banda (si calcola solo quello che serve)
    uint8_t need[XGB_N_USED_BANDS] = {0};
    for (int j = 0; j < XGB_N_FEATURES; j++) need[kFeatBand[j]] |= (uint8_t)(1u << kFeatStat[j]);

    float st[XGB_N_USED_BANDS][N_STATS];

    for (int u = 0; u < XGB_N_USED_BANDS; u++) {
        const float* a = &spectrogram.data[(size_t)kUsedBands[u] * n_frames];
        const uint8_t nd = need[u];

        float mean = 0.0f;
        if (nd & ((1u << ST_MEAN) | (1u << ST_STD))) {
            for (int t = 0; t < n_frames; t++) mean += a[t];
            mean /= (float)n_frames;
            st[u][ST_MEAN] = mean;
        }
        if (nd & (1u << ST_STD)) {
            float var = 0.0f;
            for (int t = 0; t < n_frames; t++) { const float d = a[t] - mean; var += d * d; }
            st[u][ST_STD] = sqrtf(var / (float)n_frames);
        }
        if (nd & (1u << ST_MIN)) {
            float mn = a[0];
            for (int t = 1; t < n_frames; t++) if (a[t] < mn) mn = a[t];
            st[u][ST_MIN] = mn;
        }
        if (nd & (1u << ST_DELTA_MEAN)) {
            float s = 0.0f;
            for (int t = 1; t < n_frames; t++) s += fabsf(a[t] - a[t - 1]);
            st[u][ST_DELTA_MEAN] = s / (float)(n_frames - 1);
        }
        if (nd & ((1u << ST_Q1) | (1u << ST_MEDIAN) | (1u << ST_Q3))) {
            memcpy(sorted, a, n_frames * sizeof(float));
            std::sort(sorted, sorted + n_frames);
            st[u][ST_Q1]     = percentile_linear(sorted, n_frames, 25.0f);
            st[u][ST_MEDIAN] = percentile_linear(sorted, n_frames, 50.0f);
            st[u][ST_Q3]     = percentile_linear(sorted, n_frames, 75.0f);
        }
    }

    heap_caps_free(sorted);

    for (int j = 0; j < XGB_N_FEATURES; j++) out[j] = (double)st[kFeatBand[j]][kFeatStat[j]];
    return true;
}

// ---------------------------------------------------------------------------
// FASE 2: feature (statistiche sullo spettrogramma) + inferenza XGBoost,
// a partire da uno spettrogramma gia' calcolato.
// ---------------------------------------------------------------------------
float inference_from_spectrogram(const MelSpectrogram& spectrogram) {
    if (spectrogram.data == nullptr) {
        Logger::instance().error(LOG_TAG, "inference_from_spectrogram: spectrogram.data == nullptr");
        return -1.0f;
    }

    double features[XGB_N_FEATURES];
    if (!compute_xgboost_features(spectrogram, features)) {
        return -1.0f;
    }

    // Il modello e' stato allenato sulla portata reale (nessuna de-standardizzazione dell'output)
    const float predicted_value = (float)score(features);

    if (DEBUG_MODE) {
        Logger::instance().info(LOG_TAG, "XGBoost features[0]=%.4f features[1]=%.4f features[%d]=%.4f -> portata=%.6f\n",
                                features[0], features[1], XGB_N_FEATURES - 1, features[XGB_N_FEATURES - 1], predicted_value);
    }

    return predicted_value;
}

// ---------------------------------------------------------------------------
// Wrapper di comodo: FASE 1 + FASE 2 in sequenza.
// ---------------------------------------------------------------------------
float inference_from_audio(int32_t* pcm_buffer, size_t total_samples) {

    MelSpectrogram spectrogram = compute_spectrogram_from_audio(pcm_buffer, total_samples);
    if (spectrogram.data == nullptr) {
        return -1.0f;
    }

    float predicted_value = inference_from_spectrogram(spectrogram);

    free_mel_spectrogram(spectrogram);

    return predicted_value;
}
