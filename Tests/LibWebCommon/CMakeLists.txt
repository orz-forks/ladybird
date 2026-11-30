ladybird_test_suite(LibWebCommon)

set(TEST_SOURCES
    TestCSSPixels.cpp
    TestConsoleOutputBuffer.cpp
    TestDownloadFilename.cpp
    TestGamepadSharedState.cpp
    TestGamepadStateBuffer.cpp
    TestInsecureRequestsPolicy.cpp
    TestKeyEvent.cpp
    TestPermissionSnapshot.cpp
    TestPermissionsPolicy.cpp
    TestProhibitsMixedSecurityContexts.cpp
    TestRemoteViolationDirective.cpp
    TestRendererSeed.cpp
    TestServiceWorkerTypes.cpp
    TestSiteCompatibility.cpp
    TestStorageEndpoint.cpp
    TestStorageKey.cpp
    TestStrings.cpp
    TestSystemColor.cpp
    TestWebDriverInputResponse.cpp
)

target_sources(TestLibWebCommon PRIVATE ${TEST_SOURCES})
target_link_libraries(TestLibWebCommon PRIVATE LibGfx LibHTTP LibIPC LibThreading LibURL LibWebCommon)

# The cases of one file, on their own: parasol-ladybird ctest runs them by these names.
add_test(NAME TestSystemColor COMMAND TestLibWebCommon "system_color*")
