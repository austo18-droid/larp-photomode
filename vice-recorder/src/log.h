// Vice Recorder's log: ViceRecorder.log beside the DLL.
#pragma once
#include <string>

namespace vice::log
{
    void Line(const std::string& text);
    std::wstring ModuleFolder(); // the DLL's folder, with a trailing backslash
}
