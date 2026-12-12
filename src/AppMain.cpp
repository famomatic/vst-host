#define NOMINMAX
#include <windows.h>

#include "gui/MainWindow.h"
#include "util/ConsoleLogger.h"

namespace
{
    // Writes the faulting address and a symbolised stack trace to
    // %APPDATA%/VSTHost/crash.log so a crash can be traced to a function.
    void writeCrashReport(void* platformSpecificData)
    {
        juce::String report;
        report << "---- crash " << juce::Time::getCurrentTime().toISO8601(true) << " ----\n";

        if (auto* info = static_cast<EXCEPTION_POINTERS*>(platformSpecificData))
        {
            const auto address = reinterpret_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionAddress);
            const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
            report << "exception 0x" << juce::String::toHexString(static_cast<int>(info->ExceptionRecord->ExceptionCode))
                   << " at 0x" << juce::String::toHexString(static_cast<juce::int64>(address))
                   << " (exe base 0x" << juce::String::toHexString(static_cast<juce::int64>(base))
                   << ", rva 0x" << juce::String::toHexString(static_cast<juce::int64>(address - base)) << ")\n";
        }

        report << juce::SystemStats::getStackBacktrace() << "\n";

        const auto dir = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("VSTHost");
        dir.createDirectory();
        dir.getChildFile("crash.log").appendText(report);
    }
}

class VSTHostApplication : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return "VST Host Scaffold"; }
    const juce::String getApplicationVersion() override { return "0.1.0"; }
    bool moreThanOneInstanceAllowed() override { return true; }

    void initialise(const juce::String&) override
    {
        juce::Logger::setCurrentLogger(&host::util::ConsoleLogger::instance());
        juce::SystemStats::setApplicationCrashHandler(writeCrashReport);
        // Plugin instantiation (Clear takes ~10 s) blocks the UI thread. Without
        // this Windows greys the window out and labels it "Not Responding".
        ::DisableProcessWindowsGhosting();
        mainWindow = std::make_unique<MainWindow>();
    }

    void shutdown() override
    {
        mainWindow.reset();
        juce::Logger::setCurrentLogger(nullptr);
    }

    void systemRequestedQuit() override
    {
        quit();
    }

    void anotherInstanceStarted(const juce::String&) override {}

private:
    std::unique_ptr<MainWindow> mainWindow;
};

START_JUCE_APPLICATION(VSTHostApplication)
