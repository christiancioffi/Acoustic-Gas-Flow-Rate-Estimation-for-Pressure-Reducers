#ifndef INFERENCE_H
#define INFERENCE_H

#include <stddef.h>
#include <cstdint>
#include "MelSpectrogram.h"

// FASE 1 - Preprocessing audio completo:
// normalizzazione -> filtro passa-alto -> trimming -> Mel-spectrogram.
// Va chiamata UNA SOLA VOLTA per ciclo di misura, indipendentemente da
// quanti modelli/varianti vuoi poi testare sullo stesso audio.
// In caso di errore ritorna un MelSpectrogram con data == nullptr (stessa
// convenzione già usata da calculate_mel_spectrogram in MelSpectrogram.cpp).
MelSpectrogram compute_spectrogram_from_audio(int32_t* pcm_buffer, size_t total_samples);

// FASE 2 - Feature (statistiche sullo spettrogramma) + inferenza XGBoost,
// a partire da uno spettrogramma già calcolato in FASE 1.
// Ritorna -1.0f in caso di errore (spettrogramma non valido o memoria insufficiente).
float inference_from_spectrogram(const MelSpectrogram& spectrogram);

// Wrapper di comodo che esegue FASE 1 + FASE 2 in sequenza.
float inference_from_audio(int32_t* pcm_buffer, size_t total_samples);

#endif
