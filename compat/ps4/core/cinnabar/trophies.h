#pragma once

#include <bitset>
#include <filesystem>
#include "common/types.h"

namespace Core {
class Trophies {
public:
    static constexpr s32 Platinum = 0, LastOfTheGame = 33, Max = 128;

    explicit Trophies(std::filesystem::path file);

    enum class Result { Earned, EarnedWithPlatinum, Before, NotByItself, Unknown };
    Result Earn(s32 id);

private:
    void Add(s32 id);

    std::filesystem::path file;
    std::bitset<Max> earned;
};
}
