#pragma once

// Windows only: which handles a started program gets. Without a list it
// inherits every inheritable handle the application has at that moment, also
// those meant for another program that another thread is starting. It then
// keeps the other one's output open for as long as it runs, and whoever reads
// that output to its end waits for the wrong program.

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

namespace cfw {

// The standard streams of one program that is about to start, and nothing
// else. Pass startup() with EXTENDED_STARTUPINFO_PRESENT. The handles have to
// stay open, and this object where it is, until the program has started.
class InheritedHandles {
public:
    // A stream that is null, invalid or not inheritable is left out: the
    // program then has none.
    InheritedHandles(HANDLE input, HANDLE output, HANDLE error) {
        m_startup.StartupInfo.cb = sizeof m_startup;
        m_startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        m_startup.StartupInfo.hStdInput = add(input);
        m_startup.StartupInfo.hStdOutput = add(output);
        m_startup.StartupInfo.hStdError = add(error);
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size); // only asks for the size
        m_storage.resize(size);
        const auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(m_storage.data());
        if (size == 0 || !InitializeProcThreadAttributeList(list, 1, 0, &size)) {
            return;
        }
        m_startup.lpAttributeList = list;
        m_valid = m_count == 0 || UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, m_handles.data(),
                                                            m_count * sizeof(HANDLE), nullptr, nullptr);
    }
    ~InheritedHandles() {
        if (m_startup.lpAttributeList) {
            DeleteProcThreadAttributeList(m_startup.lpAttributeList);
        }
    }
    InheritedHandles(const InheritedHandles &) = delete;
    InheritedHandles &operator=(const InheritedHandles &) = delete;

    [[nodiscard]] bool valid() const { return m_valid; }
    // For bInheritHandles: with an empty list, TRUE would mean all of them.
    [[nodiscard]] BOOL any() const { return m_count > 0 ? TRUE : FALSE; }
    [[nodiscard]] STARTUPINFOW *startup() { return &m_startup.StartupInfo; }

private:
    HANDLE add(HANDLE h) {
        DWORD flags = 0;
        if (!h || h == INVALID_HANDLE_VALUE || !GetHandleInformation(h, &flags) || !(flags & HANDLE_FLAG_INHERIT)) {
            return nullptr;
        }
        // One handle twice in the list makes the start fail.
        const auto end = m_handles.begin() + std::ptrdiff_t(m_count);
        if (std::find(m_handles.begin(), end, h) == end) {
            m_handles[m_count++] = h;
        }
        return h;
    }

    STARTUPINFOEXW m_startup{};
    std::array<HANDLE, 3> m_handles{};
    std::size_t m_count = 0;
    std::vector<std::byte> m_storage;
    bool m_valid = false;
};

} // namespace cfw

#endif
