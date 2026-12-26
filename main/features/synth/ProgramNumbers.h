#pragma once

#include <cstdio>
#include <cstring>

// Which preset a MIDI Program Change selects: numbers 1..128, at most one preset each and one number per preset.
class ProgramNumbers
{
public:
    static constexpr int kCount = 128;
    static constexpr size_t kNameSize = 64; // presetpaths::kMaxNameLen

    // "" = none
    const char *name(int number) const { return number >= 1 && number <= kCount ? names_[number - 1] : ""; }

    // 0 = none
    int numberOf(const char *name) const
    {
        if (name[0] == '\0') return 0;
        for (int i = 0; i < kCount; ++i)
            if (strcmp(names_[i], name) == 0) return i + 1;
        return 0;
    }

    // Number 0 only takes the number away. A preset that had the number loses it. False: nothing changed.
    bool assign(const char *name, int number)
    {
        if (name[0] == '\0' || strlen(name) >= kNameSize || number < 0 || number > kCount) return false;
        const int before = numberOf(name);
        if (before == number) return false;
        if (before != 0) names_[before - 1][0] = '\0';
        if (number != 0) snprintf(names_[number - 1], kNameSize, "%s", name);
        return true;
    }

    bool renamed(const char *oldName, const char *newName)
    {
        const int number = numberOf(oldName);
        return number != 0 && assign(newName, number);
    }

    void clear() { memset(names_, 0, sizeof(names_)); }

private:
    char names_[kCount][kNameSize] = {};
};
