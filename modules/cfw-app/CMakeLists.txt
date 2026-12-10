# cfw-app: the application layer: UiWindow, a native window
# showing a cfw-ui surface, and GlUiWindow, the same with OpenGL views in it.

# Assistive technology: MSAA on Windows, AT-SPI on Linux.
if(WIN32)
    set(CFW_APP_ACCESSIBILITY src/AccessibilityWin32.cpp src/ScreenCastNone.cpp)
elseif(UNIX AND NOT APPLE)
    set(CFW_APP_ACCESSIBILITY src/linux/DBus.cpp src/linux/AccessibilityAtspi.cpp src/linux/ScreenCastPortal.cpp
        src/linux/FocusedScreen.cpp src/linux/Portal.cpp)
else()
    set(CFW_APP_ACCESSIBILITY src/AccessibilityNone.cpp src/ScreenCastNone.cpp src/FocusedScreenNone.cpp)
endif()
set(CFW_APP_PLATFORM_SOURCES)
if(APPLE)
    set(CFW_APP_PLATFORM_SOURCES src/mac/DesktopCocoa.mm)
    cfw_objcxx_sources(src/mac/DesktopCocoa.mm)
endif()

cfw_add_module(cfw-app
    SOURCES
        src/Desktop.cpp
        src/GlobalShortcuts.cpp
        src/GlPaintBackend.cpp
        src/GlUiWindow.cpp
        src/UiWindow.cpp
        ${CFW_APP_ACCESSIBILITY}
        ${CFW_APP_PLATFORM_SOURCES}
    DEPENDS
        cfw-io
        cfw-platform
        cfw-ui
)
if(WIN32)
    target_link_libraries(cfw-app PRIVATE comdlg32 shell32 user32 oleacc oleaut32 ole32 uuid)
elseif(APPLE)
    target_link_libraries(cfw-app PRIVATE "-framework AppKit" "-framework UniformTypeIdentifiers")
endif()

if(CFW_BUILD_TESTS)
    cfw_add_test(cfw-app UiWindowTest)
    cfw_add_test(cfw-app GlUiWindowTest)
    cfw_add_test(cfw-app GlPaintBackendTest)
    cfw_add_test(cfw-app DesktopTest)
    if(UNIX AND NOT APPLE)
        cfw_add_test(cfw-app DBusTest)
        cfw_add_test(cfw-app AtspiTest)
        target_compile_definitions(AtspiTest PRIVATE
            CFW_ATSPI_ORACLE="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/atspi_oracle.py")
    endif()
    if(WIN32)
        cfw_add_test(cfw-app AccessibilityWin32Test)
        target_link_libraries(AccessibilityWin32Test PRIVATE oleacc oleaut32 ole32)
    endif()
endif()
