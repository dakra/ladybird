add_executable(zweipunkt main.cpp)
target_include_directories(zweipunkt PRIVATE ${LADYBIRD_SOURCE_DIR})
target_link_libraries(zweipunkt PRIVATE AK LibCore LibFileSystem LibMain LibWebCommon)

# It hands over to the Hub, which starts the other helpers.
add_dependencies(zweipunkt ladybird_build_resource_files ${ladybird_helper_processes})

if (APPLE)
    set_target_properties(zweipunkt PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:ladybird>")
endif()
ladybird_sign_helper_process(zweipunkt)
