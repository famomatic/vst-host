#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_gui_extra/juce_gui_extra.h>

namespace host::gui
{
    // Two horizontal peak bars (L over R) with fall-off and a short peak hold,
    // drawn inside node components (graph view) and list rows (list view).
    struct StereoMeter
    {
        static constexpr float kFloorDb = -60.0f;

        // Feeds one UI tick of linear peaks; returns true when the picture changed.
        bool update(float peakL, float peakR);
        void paint(juce::Graphics& g, juce::Rectangle<int> area) const;

    private:
        float levelDb[2] { kFloorDb, kFloorDb };
        float holdDb[2] { kFloorDb, kFloorDb };
        int holdAge[2] {};
    };
}
