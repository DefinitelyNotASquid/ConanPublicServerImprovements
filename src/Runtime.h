#pragma once
#include "Engine.h"

struct EngineAnchors {
    uintptr_t names{};
    Objects objects{};
    uintptr_t processEvent{};
    uintptr_t imageBase{};
    std::string executableSha256;
    std::vector<Region> sections;
};

void StartRuntime(const EngineAnchors &anchors, const std::filesystem::path &directory);
void StartImprovements(HMODULE module);
