#pragma once

#include <functional>

class plStateDataRecord;

namespace plOffline {
    inline std::function<void(unsigned, const plStateDataRecord&)> ageVaultChanged;
    inline bool enabled = false;
    void Update();
    void Post(std::function<void()> callback);
}
