#include <fstream>
#include <mutex>
#include <string>
#include <emscripten.h>
#include <fmt/chrono.h>
#include "common/logging/log.h"
#include "core/cinnabar/trophies.h"
#include "core/libraries/libs.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_trophy.h"

namespace Core {
Trophies::Trophies(std::filesystem::path file_) : file{std::move(file_)} {
    std::ifstream in{file};
    for (std::string line; std::getline(in, line);) {
        const int id = std::atoi(line.c_str());
        if (!line.empty() && line[0] >= '0' && line[0] <= '9' && id < Max) {
            earned.set(id);
        }
    }
}

void Trophies::Add(s32 id) {
    earned.set(id);
    std::filesystem::create_directories(file.parent_path());
    std::ofstream{file, std::ios::app} << fmt::format("{} {:%Y-%m-%d %H:%M:%S}\n", id, fmt::gmtime(std::time(nullptr)));
}

Trophies::Result Trophies::Earn(s32 id) {
    if (id < 0 || id >= Max) {
        return Result::Unknown;
    }
    if (id == Platinum) {
        return Result::NotByItself;
    }
    if (earned.test(id)) {
        return Result::Before;
    }
    Add(id);
    for (s32 i = Platinum + 1; i <= LastOfTheGame; ++i) {
        if (!earned.test(i)) {
            return Result::Earned;
        }
    }
    if (earned.test(Platinum)) {
        return Result::Earned;
    }
    Add(Platinum);
    return Result::EarnedWithPlatinum;
}
}

namespace Libraries::Np::NpTrophy {
namespace {
void Show(s32 id) {
    MAIN_THREAD_ASYNC_EM_ASM({ if (Module["cinnabarTrophy"]) Module["cinnabarTrophy"]($0); }, id);
}

s32 PS4_SYSV_ABI CreateContext(OrbisNpTrophyContext* context, UserService::OrbisUserServiceUserId, u32, u64) {
    if (context == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *context = 1;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI CreateHandle(OrbisNpTrophyHandle* handle) {
    if (handle == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *handle = 1;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI RegisterContext(OrbisNpTrophyContext, OrbisNpTrophyHandle, u64) {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI UnlockTrophy(OrbisNpTrophyContext, OrbisNpTrophyHandle, OrbisNpTrophyId id, OrbisNpTrophyId* platinum) {
    using Result = Core::Trophies::Result;
    static std::mutex mutex;
    std::scoped_lock lock{mutex};
    static Core::Trophies trophies{"/user/home/1000/trophy/CUSA03173.txt"};
    const Result result = trophies.Earn(id);
    LOG_INFO(Lib_NpTrophy, "trophy {}: {}", id, result == Result::Before ? "earned before" : result <= Result::EarnedWithPlatinum ? "earned" : "refused");
    if (platinum != nullptr) {
        *platinum = result == Result::EarnedWithPlatinum ? Core::Trophies::Platinum : ORBIS_NP_TROPHY_INVALID_TROPHY_ID;
    }
    switch (result) {
    case Result::Before:
        return ORBIS_NP_TROPHY_ERROR_TROPHY_ALREADY_UNLOCKED;
    case Result::NotByItself:
        return ORBIS_NP_TROPHY_ERROR_PLATINUM_CANNOT_UNLOCK;
    case Result::Unknown:
        return ORBIS_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    default:
        Show(id);
        if (result == Result::EarnedWithPlatinum) {
            Show(Core::Trophies::Platinum);
        }
        return ORBIS_OK;
    }
}
}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("XbkjbobZlCY", "libSceNpTrophy", 1, "libSceNpTrophy", CreateContext);
    LIB_FUNCTION("q7U6tEAQf7c", "libSceNpTrophy", 1, "libSceNpTrophy", CreateHandle);
    LIB_FUNCTION("TJCAxto9SEU", "libSceNpTrophy", 1, "libSceNpTrophy", RegisterContext);
    LIB_FUNCTION("28xmRUFao68", "libSceNpTrophy", 1, "libSceNpTrophy", UnlockTrophy);
}
}
