#pragma once

#include "nvapi_drs_pool/drs_pool_core.h"

namespace asyncshader::nvapi_drs
{
    struct Config
    {
        bool enabled = true;
    };

    bool Install(const Config& cfg);
    void OnDataLoaded();
    StatsSnapshot GetStats() noexcept;
}  // namespace asyncshader::nvapi_drs
