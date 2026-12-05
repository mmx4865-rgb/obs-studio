#pragma once

#include <utility>
#include <vector>

// Factory presets: parameter id -> value in real units. Parameters not listed
// are reset to their default values first.
struct FactoryPreset {
    const char* name;
    std::vector<std::pair<const char*, float>> values;
};

inline const std::vector<FactoryPreset>& factoryPresets()
{
    static const std::vector<FactoryPreset> presets = {
        {"Default", {}},
        {"Vocal - Gentle",
         {{"depth", 4.0f}, {"detail", 6.0f}, {"attack", 4.0f}, {"release", 3.0f},
          {"lowCut", 200.0f}, {"highCut", 14000.0f}}},
        {"Vocal - Harsh / Sibilance",
         {{"depth", 6.5f}, {"detail", 7.5f}, {"attack", 2.0f}, {"release", 2.5f},
          {"lowCut", 1800.0f}, {"highCut", 16000.0f}, {"tiltDetailHi", 0.3f}, {"tiltAttackHi", -0.3f},
          {"node1On", 1.0f}, {"node1Freq", 6500.0f}, {"node1Gain", 6.0f}, {"node1Width", 1.5f}}},
        {"Live Vocal - Fast",
         {{"depth", 5.0f}, {"detail", 7.0f}, {"attack", 1.5f}, {"release", 2.0f},
          {"lowCut", 250.0f}, {"highCut", 12000.0f}, {"maxCut", 12.0f}}},
        {"Speech / Streaming Mic",
         {{"depth", 4.5f}, {"detail", 6.5f}, {"attack", 2.5f}, {"release", 3.0f},
          {"lowCut", 180.0f}, {"highCut", 9000.0f}, {"maxCut", 9.0f},
          {"node1On", 1.0f}, {"node1Freq", 3000.0f}, {"node1Gain", 3.0f}, {"node1Width", 2.0f}}},
        {"Acoustic Guitar",
         {{"depth", 4.5f}, {"detail", 5.0f}, {"attack", 5.0f}, {"release", 4.0f},
          {"lowCut", 120.0f}, {"highCut", 9000.0f},
          {"node1On", 1.0f}, {"node1Freq", 250.0f}, {"node1Gain", 3.0f}, {"node1Width", 1.0f}}},
        {"Mud Control",
         {{"depth", 5.0f}, {"detail", 3.0f}, {"attack", 5.0f}, {"release", 6.0f},
          {"lowCut", 120.0f}, {"highCut", 900.0f}}},
        {"Mix Bus - Subtle",
         {{"depth", 3.0f}, {"detail", 3.0f}, {"attack", 5.0f}, {"release", 6.0f},
          {"midSide", 1.0f}, {"lowCut", 80.0f}, {"maxCut", 6.0f}}},
        {"Drum Overheads",
         {{"depth", 5.5f}, {"detail", 8.5f}, {"attack", 1.0f}, {"release", 2.0f},
          {"lowCut", 400.0f}, {"highCut", 18000.0f}, {"tiltAttackLo", 0.6f}}},
        {"Sidechain - Make Room (Mid)",
         {{"sidechain", 1.0f}, {"midSide", 1.0f}, {"depth", 6.0f}, {"detail", 4.0f},
          {"attack", 2.0f}, {"release", 4.0f}, {"maxCut", 4.0f}, {"lowCut", 200.0f}}},
    };
    return presets;
}
