set(plNetClientTest_SOURCES
    test_plNetClientMsgScreener.cpp
    test_plOfflineVault.cpp
    test_plLocalMoss.cpp
)

plasma_test(test_plNetClient SOURCES ${plNetClientTest_SOURCES})
target_include_directories(test_plNetClient PRIVATE "${PLASMA_SOURCE_ROOT}/FeatureLib")
target_link_libraries(
    test_plNetClient
    PRIVATE
        CoreLib
        pnNucleusInc
        plNetClient
        plNetGameLib
        pnNetProtocol
        plPubUtilInc
        pfAnimation
        pfAudio
        pfConsoleCore
        pfCamera
        pfConditional
        pfMessage
        gtest_main
)
