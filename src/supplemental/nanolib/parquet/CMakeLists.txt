if(NNG_ENABLE_PARQUET)
    nng_sources(parquet.cc parquet_file_queue.cc someip_parquet.cc)
    find_package(Arrow CONFIG REQUIRED)
    find_package(Parquet CONFIG REQUIRED)
    if(ENABLE_PARQUET_SHARED)
        if(TARGET Arrow::arrow_shared AND TARGET Parquet::parquet_shared)
            set(_nng_parquet_arrow_tgt Arrow::arrow_shared)
            set(_nng_parquet_parquet_tgt Parquet::parquet_shared)
        else()
            set(_nng_parquet_arrow_tgt arrow_shared)
            set(_nng_parquet_parquet_tgt parquet_shared)
        endif()
    else(ENABLE_PARQUET_SHARED)
        if(TARGET Arrow::arrow_static AND TARGET Parquet::parquet_static)
            set(_nng_parquet_arrow_tgt Arrow::arrow_static)
            set(_nng_parquet_parquet_tgt Parquet::parquet_static)
        else()
            set(_nng_parquet_arrow_tgt arrow_static)
            set(_nng_parquet_parquet_tgt parquet_static)
        endif()
    endif(ENABLE_PARQUET_SHARED)
    # QNX: Arrow may pull in librt which does not exist.
    if(CMAKE_SYSTEM_NAME MATCHES "QNX" AND TARGET ${_nng_parquet_arrow_tgt})
        get_target_property(_nng_parquet_arrow_libs
            ${_nng_parquet_arrow_tgt} INTERFACE_LINK_LIBRARIES)
        if(_nng_parquet_arrow_libs)
            list(REMOVE_ITEM _nng_parquet_arrow_libs rt)
            set_target_properties(${_nng_parquet_arrow_tgt} PROPERTIES
                INTERFACE_LINK_LIBRARIES "${_nng_parquet_arrow_libs}")
        endif()
    endif()
    add_library(nng_parquet_deps INTERFACE)
    target_link_libraries(nng_parquet_deps INTERFACE
        ${_nng_parquet_arrow_tgt} ${_nng_parquet_parquet_tgt})
    if(CMAKE_SYSTEM_NAME MATCHES "QNX" AND NOT ENABLE_PARQUET_SHARED)
        target_link_libraries(nng_parquet_deps INTERFACE m)
    endif()
    foreach(_nng_parquet_dep ${_nng_parquet_arrow_tgt} ${_nng_parquet_parquet_tgt})
        get_target_property(_nng_parquet_incs ${_nng_parquet_dep} INTERFACE_INCLUDE_DIRECTORIES)
        if(_nng_parquet_incs)
            nng_include_directories(${_nng_parquet_incs})
        endif()
        get_target_property(_nng_parquet_defs ${_nng_parquet_dep} INTERFACE_COMPILE_DEFINITIONS)
        if(_nng_parquet_defs)
            nng_defines(${_nng_parquet_defs})
        endif()
    endforeach()
    if(TARGET nng_testing)
        target_link_libraries(nng_testing PRIVATE nng_parquet_deps)
    endif()

    # Arrow encryption key API: 14 = std::string + DeepClone (default),
    # >=22 = SecureString (Arrow 22.0.0+, no DeepClone). Override with
    # -DNNG_ARROW_VERSION_MAJOR=<major>.
    # parquet_file_queue.h uses std::optional (C++17). Linking Arrow as a
    # CMake target used to inject cxx_std_17; keep that floor here so
    # GCC 7 toolchains (Linaro / ubuntu18) still compile. >=24 needs C++20.
    set(NNG_ARROW_VERSION_MAJOR 14 CACHE STRING
        "Arrow major version for parquet encryption API (14, >=22, or >=24)")
    nng_defines(NNG_ARROW_VERSION_MAJOR=${NNG_ARROW_VERSION_MAJOR})
    message(STATUS "Parquet NNG_ARROW_VERSION_MAJOR=${NNG_ARROW_VERSION_MAJOR}")
    if(NNG_ARROW_VERSION_MAJOR GREATER_EQUAL 24)
        set(_nng_parquet_cxx 20)
    else()
        set(_nng_parquet_cxx 17)
    endif()
    set_property(TARGET nng PROPERTY CXX_STANDARD ${_nng_parquet_cxx})
    set_property(TARGET nng PROPERTY CXX_STANDARD_REQUIRED ON)
    if(TARGET nng_testing)
        set_property(TARGET nng_testing PROPERTY CXX_STANDARD ${_nng_parquet_cxx})
        set_property(TARGET nng_testing PROPERTY CXX_STANDARD_REQUIRED ON)
    endif()
    if(NNG_ARROW_VERSION_MAJOR GREATER_EQUAL 24)
        message(STATUS "Parquet NNG_ARROW_VERSION_MAJOR=${NNG_ARROW_VERSION_MAJOR} requires C++20")
    endif()

    if(NNG_TESTS AND NOT BUILD_SHARED_LIBS)
        add_executable(someip_parquet_test someip_parquet_test.cc)
        target_link_libraries(someip_parquet_test nng_testing nng_parquet_deps)
        target_include_directories(someip_parquet_test PRIVATE
            ${PROJECT_SOURCE_DIR}/tests
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/include)
        set_property(TARGET someip_parquet_test PROPERTY CXX_STANDARD ${_nng_parquet_cxx})
        add_test(NAME ${NNG_TEST_PREFIX}.someip_parquet_test
            COMMAND someip_parquet_test -t -v)
        set_tests_properties(${NNG_TEST_PREFIX}.someip_parquet_test
            PROPERTIES TIMEOUT 180)

        # The executable replaces nothrow new to exercise the allocator's
        # real NULL returns, rather than replacing parquet_*_alloc itself.
        add_executable(parquet_alloc_test parquet_alloc_test.cc)
        target_link_libraries(parquet_alloc_test nng_testing)
        target_include_directories(parquet_alloc_test PRIVATE
            ${PROJECT_SOURCE_DIR}/tests
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/include)
        set_property(TARGET parquet_alloc_test PROPERTY CXX_STANDARD ${_nng_parquet_cxx})
        add_test(NAME ${NNG_TEST_PREFIX}.parquet_alloc_test
            COMMAND parquet_alloc_test -t -v)
        set_tests_properties(${NNG_TEST_PREFIX}.parquet_alloc_test
            PROPERTIES TIMEOUT 180)
    endif()
endif()
