
macro (add_server_test)
    set (TEST_SOURCES "${ARGN}")
    list (POP_FRONT TEST_SOURCES) # target

    add_executable(${ARGV0} ${TEST_SOURCES} test_data.c server_handlers.c init_server_socket.c test_utils_service_server.c test_small_upload_service_server.c test_large_download_service_server.c)
    add_dependencies(${ARGV0} test_protocols)
    if (GRACHT_C_BUILD_SHARED)
        target_compile_definitions(${ARGV0} PUBLIC -DGRACHT_SHARED_LIBRARY)
        target_link_libraries(${ARGV0} gracht)
    else ()
        target_link_libraries(${ARGV0} gracht_static)
    endif ()
    if (UNIX)
        target_link_libraries(${ARGV0} -lrt -lc)
        if (HAVE_PTHREAD)
            target_link_libraries(${ARGV0} -lpthread)
        endif ()
    elseif (WIN32)
        target_link_libraries(${ARGV0} ws2_32 wsock32)
    endif ()
endmacro()

macro (add_client_test)
    set (TEST_SOURCES "${ARGN}")
    list (POP_FRONT TEST_SOURCES) # target

    add_executable(${ARGV0} ${TEST_SOURCES} test_data.c init_client_socket.c test_utils_service_client.c test_small_upload_service_client.c test_large_download_service_client.c)
    add_dependencies(${ARGV0} test_protocols)
    if (GRACHT_C_BUILD_SHARED)
        target_compile_definitions(${ARGV0} PUBLIC -DGRACHT_SHARED_LIBRARY)
        target_link_libraries(${ARGV0} gracht)
    else ()
        target_link_libraries(${ARGV0} gracht_static)
    endif ()
    if (UNIX)
        target_link_libraries(${ARGV0} -lrt -lc)
        if (HAVE_PTHREAD)
            target_link_libraries(${ARGV0} -lpthread)
        endif ()
    elseif (WIN32)
        target_link_libraries(${ARGV0} ws2_32 wsock32)
    endif ()
endmacro()

include_directories(${CMAKE_BINARY_DIR} ${CMAKE_CURRENT_BINARY_DIR} ../include)

add_custom_command(
    OUTPUT  test_utils_service_server.c test_utils_service_server.h test_utils_service_client.c test_utils_service_client.h test_utils_service.h test_small_upload_service_server.c test_small_upload_service_server.h test_small_upload_service_client.c test_small_upload_service_client.h test_small_upload_service.h test_large_download_service_server.c test_large_download_service_server.h test_large_download_service_client.c test_large_download_service_client.h test_large_download_service.h
    COMMAND python3 ${CMAKE_SOURCE_DIR}/generator/parser.py --service ${CMAKE_CURRENT_SOURCE_DIR}/protocols/test_service.gr --out ${CMAKE_CURRENT_BINARY_DIR} --lang-c --server --client
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/protocols/test_service.gr ${CMAKE_SOURCE_DIR}/generator/parser.py ${CMAKE_SOURCE_DIR}/generator/languages/langc.py
)
add_custom_target(
    test_protocols
    DEPENDS test_utils_service_server.c test_utils_service_client.c test_small_upload_service_server.c test_small_upload_service_client.c test_large_download_service_server.c test_large_download_service_client.c
)

configure_file(run-tests.sh ${CMAKE_BINARY_DIR}/run-tests.sh COPYONLY)

if (UNIX)
    add_definitions("-ggdb")
endif ()

# Client test applications
add_client_test(gclient_0 client/test_string.c)
add_client_test(gclient_1 client/test_structure.c)
add_client_test(gclient_2 client/test_events.c)
add_client_test(gclient_3 client/test_variable.c)
add_client_test(gclient_4 client/test_deferring.c)
add_client_test(gclient_5 client/test_multiple.c)
add_client_test(gclient_6 client/test_streams.c)
add_client_test(gclient_7 client/test_shutdown.c)

# Server test applications
add_server_test(gserver server/main.c)
add_server_test(gserver_mt server_mt/main.c)

# In-memory transport tests exercise the real client runtime without a server,
# sleeps, sockets, or scheduler timing assumptions. Keep their names separate
# from gclient_*: run-tests.sh runs those against an external server.
add_executable(client_runtime_test client/test_runtime.c)
if (GRACHT_C_BUILD_STATIC)
    target_link_libraries(client_runtime_test gracht_static)
else ()
    target_link_libraries(client_runtime_test gracht)
endif ()
if (UNIX AND HAVE_PTHREAD)
    target_link_libraries(client_runtime_test pthread)
endif ()
foreach (scenario pending correlation peer duplicate unknown event abandon
                  await-error-abandon await-result await-busy await-multiple
                  await-sync-any await-sync-all await-sync-error
                  await-sync-timeout await-async-timeout)
    add_test(NAME client_runtime_${scenario} COMMAND client_runtime_test ${scenario})
endforeach ()

add_executable(client_recv_prefix_test client/test_recv_prefix.c)
if (GRACHT_C_BUILD_STATIC)
    target_link_libraries(client_recv_prefix_test gracht_static)
else ()
    target_link_libraries(client_recv_prefix_test gracht)
endif ()
if (UNIX AND HAVE_PTHREAD)
    target_link_libraries(client_recv_prefix_test pthread)
endif ()
add_test(NAME client_recv_prefix COMMAND client_recv_prefix_test)

add_executable(server_registration_test server/test_registration.c)
if (GRACHT_C_BUILD_STATIC)
    target_link_libraries(server_registration_test gracht_static)
else ()
    target_link_libraries(server_registration_test gracht)
endif ()
if (UNIX AND HAVE_PTHREAD)
    target_link_libraries(server_registration_test pthread)
endif ()
add_test(NAME server_registration COMMAND server_registration_test)

set_tests_properties(server_registration PROPERTIES TIMEOUT 10)

add_executable(server_subscriptions_test server/test_subscriptions.c)
if (GRACHT_C_BUILD_STATIC)
    target_link_libraries(server_subscriptions_test gracht_static)
else ()
    target_link_libraries(server_subscriptions_test gracht)
endif ()
if (UNIX AND HAVE_PTHREAD)
    target_link_libraries(server_subscriptions_test pthread)
endif ()
add_test(NAME server_subscriptions COMMAND server_subscriptions_test)
set_tests_properties(server_subscriptions PROPERTIES TIMEOUT 10)

add_executable(server_security_test server/test_security.c)
if (GRACHT_C_BUILD_STATIC)
    target_link_libraries(server_security_test gracht_static)
else ()
    target_link_libraries(server_security_test gracht)
endif ()
if (UNIX AND HAVE_PTHREAD)
    target_link_libraries(server_security_test pthread)
endif ()
add_test(NAME server_security COMMAND server_security_test)
set_tests_properties(server_security PROPERTIES TIMEOUT 10)

if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND GRACHT_C_LINK_SOCKET)
    add_executable(server_socket_security_test server/test_socket_security.c)
    if (GRACHT_C_BUILD_STATIC)
        target_link_libraries(server_socket_security_test gracht_static)
    else ()
        target_link_libraries(server_socket_security_test gracht)
    endif ()
    if (HAVE_PTHREAD)
        target_link_libraries(server_socket_security_test pthread)
    endif ()
    foreach (transport stream datagram)
        add_test(NAME server_socket_security_${transport} COMMAND server_socket_security_test ${transport})
        add_test(NAME server_socket_security_${transport}_pool COMMAND server_socket_security_test ${transport} pool)
        set_tests_properties(server_socket_security_${transport} server_socket_security_${transport}_pool PROPERTIES TIMEOUT 10)
    endforeach ()

    add_executable(client_socket_timeout_test client/test_socket_timeout.c)
    if (GRACHT_C_BUILD_STATIC)
        target_link_libraries(client_socket_timeout_test gracht_static)
    else ()
        target_link_libraries(client_socket_timeout_test gracht)
    endif ()
    if (HAVE_PTHREAD)
        target_link_libraries(client_socket_timeout_test pthread)
    endif ()
    add_test(NAME client_socket_timeout COMMAND client_socket_timeout_test)
    set_tests_properties(client_socket_timeout PROPERTIES TIMEOUT 10)
endif ()

# Includes client.c to intercept the exact registration/wait boundary.
if (GRACHT_C_BUILD_STATIC)
add_executable(client_await_test client/test_await.c)
target_link_libraries(client_await_test gracht_static)
if (UNIX AND HAVE_PTHREAD)
    target_link_libraries(client_await_test pthread)
endif ()
foreach (scenario early spurious all any normal duplicate concurrent-all concurrent-any sync-locked)
    add_test(NAME client_await_${scenario} COMMAND client_await_test ${scenario})
    set_tests_properties(client_await_${scenario} PROPERTIES TIMEOUT 10)
endforeach ()
endif ()
