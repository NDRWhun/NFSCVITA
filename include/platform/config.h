#ifndef PLATFORM_CONFIG_H_
#define PLATFORM_CONFIG_H_

namespace pf
{

// Optional key=value settings file; missing file or key means the default. Lines starting with # are comments.
// Invalid lines and values are logged and ignored. The playtest build (NFSC_PLAYTEST) takes only the keys a player may
// set (Players in config.cpp); any other key gets one error line and is ignored.
class Config
{
public:
    static void load(const char* path);
    // False if the key is missing or its value invalid (logged); value is then unchanged.
    // Booleans: 1/0, true/false, yes/no, on/off in any case. Integers: decimal.
    static bool tryGetBool(const char* key, bool* value);
    static bool tryGetInt(const char* key, int* value);
    static bool getBool(const char* key, bool defaultValue);
    static int  getInt(const char* key, int defaultValue);
    static const char* getString(const char* key, const char* defaultValue);

    // Development keys (diagnostics, comparisons, experiments): read in development builds; in the playtest build the
    // default, a constant.
#ifdef NFSC_PLAYTEST
    static constexpr bool devBool(const char*, bool defaultValue) { return defaultValue; }
    static constexpr int devInt(const char*, int defaultValue) { return defaultValue; }
    static constexpr const char* devString(const char*, const char* defaultValue) { return defaultValue; }
#else
    static bool devBool(const char* key, bool defaultValue) { return getBool(key, defaultValue); }
    static int devInt(const char* key, int defaultValue) { return getInt(key, defaultValue); }
    static const char* devString(const char* key, const char* defaultValue) { return getString(key, defaultValue); }
#endif
};

}

#endif
