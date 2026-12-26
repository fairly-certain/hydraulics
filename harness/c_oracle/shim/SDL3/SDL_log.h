#ifndef HYDRAULICS_C_ORACLE_SDL_LOG_H
#define HYDRAULICS_C_ORACLE_SDL_LOG_H

#include <stdio.h>

#define SDL_LOG_CATEGORY_APPLICATION 0

#define SDL_LogVerbose(cat, ...) do { (void) (cat); if (0) fprintf(stderr, __VA_ARGS__); } while (0)
#define SDL_LogDebug(cat, ...) do { (void) (cat); if (0) fprintf(stderr, __VA_ARGS__); } while (0)
#define SDL_LogInfo(cat, ...) do { (void) (cat); if (0) fprintf(stderr, __VA_ARGS__); } while (0)
#define SDL_LogWarn(cat, fmt, ...) \
    do { (void) (cat); fprintf(stderr, "WARN: " fmt "\n", ## __VA_ARGS__); } while (0)
#define SDL_LogError(cat, fmt, ...) \
    do { (void) (cat); fprintf(stderr, "ERROR: " fmt "\n", ## __VA_ARGS__); } while (0)

#endif
