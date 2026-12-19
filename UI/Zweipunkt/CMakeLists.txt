add_executable(zweipunkt main.cpp)
target_include_directories(zweipunkt PRIVATE ${LADYBIRD_SOURCE_DIR})
target_link_libraries(zweipunkt PRIVATE AK LibCore LibFileSystem LibMain LibWebCommon)

# It hands over to the Hub, which starts the other helpers.
add_dependencies(zweipunkt ${ladybird_helper_processes})

if (NOT ZWEIPUNKT_ONLY)
    add_dependencies(zweipunkt ladybird_build_resource_files)
    if (APPLE)
        set_target_properties(zweipunkt PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:ladybird>")
    endif()
else()
    include(../cmake/ResourceFiles.cmake)
    if (APPLE)
        # The sandbox lets the helpers read the application bundle that they are in.
        set(contents_dir "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/Zweipunkt.app/Contents")
        set_target_properties(zweipunkt ${ladybird_helper_processes} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${contents_dir}/MacOS")
        copy_resources_to_build("${contents_dir}/Resources" zweipunkt)
    else()
        set_target_properties(${ladybird_helper_processes} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${IN_BUILD_PREFIX}${CMAKE_INSTALL_LIBEXECDIR}")
        copy_resources_to_build("${CMAKE_BINARY_DIR}/${IN_BUILD_PREFIX}${CMAKE_INSTALL_DATADIR}/Lagom" zweipunkt)
    endif()
endif()
ladybird_sign_helper_process(zweipunkt)
