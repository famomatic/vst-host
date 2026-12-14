#include "gui/LevelMeter.h"

namespace host::gui
{
    namespace
    {
        constexpr float kFallDbPerTick = 1.2f; // ~36 dB/s at 30 Hz
        constexpr int kHoldTicks = 30;         // peak marker stays ~1 s
    }

    bool StereoMeter::update(float peakL, float peakR)
    {
        const float peaks[2] = { peakL, peakR };
        bool changed = false;
        for (int i = 0; i < 2; ++i)
        {
            const float db = juce::jmax(kFloorDb, juce::Decibels::gainToDecibels(peaks[i], kFloorDb));
            const float before = levelDb[i];
            const float beforeHold = holdDb[i];
            levelDb[i] = db >= levelDb[i] ? db : juce::jmax(db, levelDb[i] - kFallDbPerTick);

            if (db >= holdDb[i])
            {
                holdDb[i] = db;
                holdAge[i] = 0;
            }
            else if (++holdAge[i] > kHoldTicks)
            {
                holdDb[i] = juce::jmax(kFloorDb, holdDb[i] - kFallDbPerTick);
            }
            changed = changed || before != levelDb[i] || beforeHold != holdDb[i];
        }
        return changed;
    }

    void StereoMeter::paint(juce::Graphics& g, juce::Rectangle<int> area) const
    {
        const int gap = 2;
        const int barH = juce::jmax(2, (area.getHeight() - gap) / 2);
        const auto xFor = [&](juce::Rectangle<int> bar, float db)
        {
            const float t = juce::jlimit(0.0f, 1.0f, (db - kFloorDb) / -kFloorDb);
            return bar.getX() + juce::roundToInt(t * static_cast<float>(bar.getWidth()));
        };

        for (int ch = 0; ch < 2; ++ch)
        {
            const juce::Rectangle<int> bar(area.getX(), area.getY() + ch * (barH + gap), area.getWidth(), barH);
            g.setColour(juce::Colour(0xff2c2c2c));
            g.fillRect(bar);

            // green up to -12 dB, yellow up to -3 dB, red above
            const int end = xFor(bar, levelDb[ch]);
            const int yellowX = xFor(bar, -12.0f);
            const int redX = xFor(bar, -3.0f);
            const auto fill = [&](int x0, int x1, juce::Colour c)
            {
                const int b = juce::jmin(x1, end);
                if (b > x0)
                {
                    g.setColour(c);
                    g.fillRect(x0, bar.getY(), b - x0, bar.getHeight());
                }
            };
            fill(bar.getX(), yellowX, juce::Colour(0xff3fbf5f));
            fill(yellowX, redX, juce::Colour(0xffe0c030));
            fill(redX, bar.getRight(), juce::Colour(0xffe04040));

            if (holdDb[ch] > kFloorDb)
            {
                g.setColour(juce::Colours::white);
                g.fillRect(juce::jlimit(bar.getX(), bar.getRight() - 1, xFor(bar, holdDb[ch])), bar.getY(), 1, bar.getHeight());
            }
        }
    }
}
