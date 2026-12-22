// The WeRemote build has a single interactive process. Keep upstream's host,
// tray, local API and discovery out of the launch path, including --tray
// shortcuts left by an earlier release.
#include "cli/Cli.h"
#include "Service.h"
#include "Lock.h"
#include <windows.h>
#include <string_view>

namespace tv {
int runPanel(HINSTANCE instance, std::wstring_view cmdLine, int show);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const auto args = tv::commandLineArgs();
    if (args.size() > 1) {
        const auto& cmd = args[1];
        if (cmd == "--lock-service") return tv::weremote::installedCopy() ? tv::runService() : 2;
        if (cmd == "--lock-host") return tv::weremote::lockHost();
        if (cmd == "--lock-settings" && args.size()==4) return tv::weremote::configureLock(args[2],args[3]);
        if (cmd == "--lock-disable" && args.size()==2) return tv::weremote::configureLock({},{});
        if (cmd == "weremote" || cmd == "--help" || cmd == "-h" || cmd == "help") return tv::runCli(args, true);
        if (cmd != "--weremote" && cmd != "--panel" && cmd != "--tray") return 2;
    }
    return tv::runPanel(instance, L"--weremote", show == SW_HIDE ? SW_SHOWNORMAL : show);
}
