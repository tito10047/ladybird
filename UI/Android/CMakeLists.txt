# The native part of the Android library in ladybird/: the engine that the UI process runs. Each helper is a library of
# its own (see ladybird_helper_process_executable()), which a service of the application loads.
add_library(ladybird SHARED
    ladybird/src/main/cpp/HelperLauncher.cpp
    ladybird/src/main/cpp/JNIHelpers.cpp
    ladybird/src/main/cpp/LadybirdEngine.cpp
    ladybird/src/main/cpp/WebViewImplementationNative.cpp
    ladybird/src/main/cpp/WindowPresenter.cpp
)
target_link_libraries(ladybird PRIVATE android log EGL GLESv3)
# Only the entry points for Kotlin are for others to call. The static libraries from vcpkg stay to this library.
target_link_options(ladybird PRIVATE "LINKER:--exclude-libs,ALL")

create_ladybird_bundle(ladybird)

include(../cmake/AndroidExtras.cmake)
