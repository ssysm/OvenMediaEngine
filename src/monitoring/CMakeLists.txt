ome_add_static_library(monitoring
    SOURCES_DIRS
        alert
        openmetrics
    EXCLUDE
        "webrtc_resilience_metrics.cpp"
    DEPS
        address_utilities
        base_info
        http
        json_serdes
        config
        ovlibrary
)

target_sources(monitoring PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/openmetrics/webrtc_resilience_metrics.cpp"
)

if(OME_BUILD_TESTS)
    file(GLOB_RECURSE _srcs "${CMAKE_CURRENT_SOURCE_DIR}/*_test.cpp")
    ome_add_tests(ome_test_monitoring
        SRCS ${_srcs}
    )
endif()
