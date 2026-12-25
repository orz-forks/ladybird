ladybird_test_suite(LibSandbox)
target_link_libraries(TestLibSandbox PRIVATE LibSandbox)

# Reads the policy of every helper, which each says in a header that its launcher reads too.
target_sources(TestLibSandbox PRIVATE TestHelperPolicies.cpp)
target_include_directories(TestLibSandbox PRIVATE ${LADYBIRD_SOURCE_DIR}/Services)

if (LINUX)
    # Applies the real sandboxes of the image decoder, the RequestServer and the WebRTCClient, so it builds their sandbox
    # sources.
    target_sources(TestLibSandbox PRIVATE
        TestFileBroker.cpp
        TestImageDecoderSandbox.cpp
        TestLandlock.cpp
        TestRequestServerSandbox.cpp
        TestSeccomp.cpp
        TestWebRTCClientSandbox.cpp
        ${LADYBIRD_SOURCE_DIR}/Services/ImageDecoder/SandboxLinux.cpp
        ${LADYBIRD_SOURCE_DIR}/Services/RequestServer/SandboxLinux.cpp
        ${LADYBIRD_SOURCE_DIR}/Services/WebRTCClient/SandboxLinux.cpp
    )
    target_link_libraries(TestLibSandbox PRIVATE CURL::libcurl OpenSSL::Crypto)
endif()

if (APPLE)
    # Applies the real sandboxes of the helpers, so it builds their sandbox sources.
    target_sources(TestLibSandbox PRIVATE
        TestHelperSandboxes.cpp
        TestSeatbelt.cpp
        ${LADYBIRD_SOURCE_DIR}/Services/Compositor/SandboxMacOS.cpp
        ${LADYBIRD_SOURCE_DIR}/Services/RendererSandboxMacOS.cpp
    )
    target_link_libraries(TestLibSandbox PRIVATE LibWebView
        "-framework CoreFoundation" "-framework CoreServices" "-framework IOKit"
        "-framework IOSurface" "-framework Security" "-framework CoreGraphics"
    )
endif()
