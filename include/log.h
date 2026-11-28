// Registro (log) por nodo. Seguro entre hilos (un mutex evita que se mezclen las líneas).
// NO es async-signal-safe: nunca llamarlo desde el manejador de SIGSEGV, porque usa mutex y
// stdio; si la señal interrumpe a un hilo que ya tiene ese mutex habría un interbloqueo.
#pragma once
#include <string>

enum LogLevel { LOG_LVL_ERROR = 0, LOG_LVL_WARN = 1, LOG_LVL_INFO = 2, LOG_LVL_DEBUG = 3 };

// Abre <dir>/node-<tag>.log (crea dir). `level` es ERROR, WARN, INFO o DEBUG.
// Devuelve false si el nivel no existe o no se puede abrir el archivo.
bool log_init(const std::string& dir, const std::string& level, const std::string& tag);
void log_close();
bool log_enabled(LogLevel lvl);
void log_write(LogLevel lvl, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

#define LOG_ERROR(...) log_write(LOG_LVL_ERROR, __VA_ARGS__)
#define LOG_WARN(...) log_write(LOG_LVL_WARN, __VA_ARGS__)
#define LOG_INFO(...) log_write(LOG_LVL_INFO, __VA_ARGS__)
#define LOG_DEBUG(...) log_write(LOG_LVL_DEBUG, __VA_ARGS__)
