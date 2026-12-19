#include "Logger.h"

#include <cstring>
#include <sys/stat.h>

#include "esp_timer.h"
#include <time.h>
#include <unistd.h>

namespace {
constexpr size_t kMaxLogLineLen = 256;

// Crea la cartella che contiene logFilePath, se non esiste già.
// Necessario su filesystem con vere directory (LittleFS, FATFS);
// su SPIFFS (che è "flat") mkdir non serve ma non dà comunque fastidio:
// fallisce con ENOENT/EEXIST a seconda dei casi e viene ignorato.
void ensureParentDirExists(const char* logFilePath) {
    const char* lastSlash = strrchr(logFilePath, '/');
    if (lastSlash == nullptr || lastSlash == logFilePath) {
        return; // nessuna sottocartella nel path
    }

    char dirPath[128];
    size_t dirLen = static_cast<size_t>(lastSlash - logFilePath);
    if (dirLen >= sizeof(dirPath)) {
        dirLen = sizeof(dirPath) - 1;
    }
    memcpy(dirPath, logFilePath, dirLen);
    dirPath[dirLen] = '\0';

    struct stat st;
    if (stat(dirPath, &st) == 0) {
        return; // esiste già
    }

    mkdir(dirPath, 0775); // ignora l'errore: se fallisce, fopen() più avanti lo segnalerà comunque
}
}

Logger& Logger::instance() {
    static Logger sInstance;
    return sInstance;
}

Logger::~Logger() {
    deinit();
}

bool Logger::init(const char* logFilePath, size_t maxFileSizeBytes, uint8_t maxRotatedFiles) {
    if (mInitialized || logFilePath == nullptr) {
        return false;
    }

    mMutex = xSemaphoreCreateMutex();
    if (mMutex == nullptr) {
        return false;
    }

    strncpy(mLogFilePath, logFilePath, sizeof(mLogFilePath) - 1);
    mLogFilePath[sizeof(mLogFilePath) - 1] = '\0';

    mMaxFileSizeBytes = maxFileSizeBytes;
    mMaxRotatedFiles = maxRotatedFiles;

    ensureParentDirExists(mLogFilePath);

    // Apre in append: se il file esiste continua a scrivere in coda,
    // altrimenti lo crea.
    mFile = fopen(mLogFilePath, "a");
    if (mFile == nullptr) {
        vSemaphoreDelete(mMutex);
        mMutex = nullptr;
        return false;
    }

    // Buffer pieno da 4 KB: fprintf accumula in RAM e scrive a blocchi.
    setvbuf(mFile, mFileBuf, _IOFBF, sizeof(mFileBuf));
    mLastSyncUs = esp_timer_get_time();

    mInitialized = true;
    return true;
}

void Logger::deinit() {
    if (!mInitialized) {
        return;
    }
    if (mMutex != nullptr) {
        xSemaphoreTake(mMutex, portMAX_DELAY);
    }
    if (mFile != nullptr) {
        fflush(mFile);
        fsync(fileno(mFile));
        fclose(mFile);
        mFile = nullptr;
    }
    if (mMutex != nullptr) {
        xSemaphoreGive(mMutex);
        vSemaphoreDelete(mMutex);
        mMutex = nullptr;
    }
    mInitialized = false;
}

const char* Logger::levelToString(LogLevel level) {
    switch (level) {
        case LogLevel::LOG_DEBUG: return "DEBUG";
        case LogLevel::LOG_INFO:  return "INFO";
        case LogLevel::LOG_WARN:  return "WARN";
        case LogLevel::LOG_ERROR: return "ERROR";
        default:                  return "?????";
    }
}

const char* Logger::levelToColor(LogLevel level) {
    switch (level) {
        case LogLevel::LOG_DEBUG: return kColorYellow;
        case LogLevel::LOG_INFO:  return kColorWhite;
        case LogLevel::LOG_WARN:  return kColorMagenta;
        case LogLevel::LOG_ERROR: return kColorRed;
        default:                  return kColorReset;
    }
}

void Logger::debug(const char* tag, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logInternal(LogLevel::LOG_DEBUG, tag, fmt, args);
    va_end(args);
}

void Logger::info(const char* tag, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logInternal(LogLevel::LOG_INFO, tag, fmt, args);
    va_end(args);
}

void Logger::warn(const char* tag, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logInternal(LogLevel::LOG_WARN, tag, fmt, args);
    va_end(args);
}

void Logger::error(const char* tag, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logInternal(LogLevel::LOG_ERROR, tag, fmt, args);
    va_end(args);
}

void Logger::logInternal(LogLevel level, const char* tag, const char* fmt, va_list args) {
    if (!mInitialized) {
        return;
    }

    char message[kMaxLogLineLen];
    vsnprintf(message, sizeof(message), fmt, args);

    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);

    char timeStr[20]; // Formato: YYYY-MM-DD HH:MM:SS
    strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", &timeinfo);

    if (xSemaphoreTake(mMutex, portMAX_DELAY) != pdTRUE) {
        return;
    }

    // --- stampa a console, colorata in base al livello ---
    printf("%s[%s][%-5s][%s] %s%s\n",
           levelToColor(level),
           timeStr,
           levelToString(level),
           tag != nullptr ? tag : "-",
           message,
           kColorReset);

    // --- scrittura su file, senza codici colore ANSI ---
    if (mFile != nullptr) {
        fprintf(mFile, "[%s][%-5s][%s] %s\n",
                timeStr,
                levelToString(level),
                tag != nullptr ? tag : "-",
                message);

        // Sync fisico solo su errori o ogni kSyncIntervalUs, non a ogni riga.
        const int64_t nowUs = esp_timer_get_time();
        if (level == LogLevel::LOG_ERROR || (nowUs - mLastSyncUs) >= kSyncIntervalUs) {
            fflush(mFile);
            fsync(fileno(mFile));
            mLastSyncUs = nowUs;
        }
    }

    rotateIfNeeded();

    xSemaphoreGive(mMutex);
}

// NOTA: va chiamata SEMPRE con il mutex già acquisito dal chiamante
// (vedi logInternal), non prende il lock da sola.
void Logger::rotateIfNeeded() {
    if (mFile == nullptr || mMaxFileSizeBytes == 0) {
        return;
    }

    long currentSize = ftell(mFile);
    if (currentSize < 0 || static_cast<size_t>(currentSize) < mMaxFileSizeBytes) {
        return;
    }

    rotateNow();
}

void Logger::rotateNow() {
    // Chiude il file corrente prima di rinominare qualsiasi cosa
    // (fclose svuota il buffer residuo).
    if (mFile != nullptr) {
        fflush(mFile);
        fsync(fileno(mFile));
        fclose(mFile);
        mFile = nullptr;
    }

    char oldPath[160];
    char newPath[160];

    // Separa "/sdcard/log" da ".txt" per costruire log_1.txt, log_2.txt, ...
    char stem[128];
    const char* ext = strrchr(mLogFilePath, '.');
    size_t stemLen = ext ? static_cast<size_t>(ext - mLogFilePath) : strlen(mLogFilePath);
    if (stemLen >= sizeof(stem)) stemLen = sizeof(stem) - 1;
    memcpy(stem, mLogFilePath, stemLen);
    stem[stemLen] = '\0';
    if (ext == nullptr) ext = "";

    // Fa scorrere i backup più vecchi: log_2.txt -> log_3.txt, log_1.txt -> log_2.txt, ecc.
    // Il più vecchio (log_<maxRotatedFiles>.txt) viene sovrascritto/perso.
    for (int i = static_cast<int>(mMaxRotatedFiles) - 1; i >= 1; --i) {
        snprintf(oldPath, sizeof(oldPath), "%s_%d%s", stem, i, ext);
        snprintf(newPath, sizeof(newPath), "%s_%d%s", stem, i + 1, ext);
        // rename() su un file inesistente fallisce silenziosamente: va bene così,
        // non tutti gli indici esistono finché la rotazione non è "a regime".
        remove(newPath);
        rename(oldPath, newPath);
    }

    // log.txt -> log_1.txt
    snprintf(newPath, sizeof(newPath), "%s_1%s", stem, ext);
    remove(newPath);
    rename(mLogFilePath, newPath);

    // Riapre un log.txt vuoto e pulito.
    mFile = fopen(mLogFilePath, "w");
    if (mFile != nullptr) {
        setvbuf(mFile, mFileBuf, _IOFBF, sizeof(mFileBuf));
        mLastSyncUs = esp_timer_get_time();
    }
}
