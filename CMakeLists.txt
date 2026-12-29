cmake_minimum_required(VERSION 3.15)

project(mt5bridge_cpp LANGUAGES C CXX)

include(CTest)

option(MT5BRIDGE_BUILD_RUNTIME "Build the CPython-backed mt5_bridge.dll" ON)
option(BUILD_EXAMPLES "Build example programs" ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Lightweight consumer target. Linking this target never searches for Python.
add_library(mt5bridge_client INTERFACE)
target_include_directories(mt5bridge_client INTERFACE
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
if(WIN32)
    target_link_libraries(mt5bridge_client INTERFACE bcrypt)
endif()
add_library(mt5bridge::client ALIAS mt5bridge_client)
set_target_properties(mt5bridge_client PROPERTIES EXPORT_NAME client)

# The concrete journal store is Windows-specific but remains independent of
# the CPython-backed runtime DLL. Consumers that need durable operation
# persistence link this small native target alongside mt5bridge::client.
add_library(mt5bridge_journal STATIC
            src/dispatch/file_store_support.cpp
            src/dispatch/file_journal_store.cpp
            src/dispatch/file_broker_allocation_store.cpp
            src/dispatch/file_managed_ownership_basis_store.cpp
            src/dispatch/file_managed_deal_settlement_store.cpp
            src/dispatch/file_managed_settlement_preparation_store.cpp
            src/dispatch/file_managed_allocation_store.cpp
            src/dispatch/file_managed_opening_fact_store.cpp
            src/dispatch/file_managed_opening_allocation_store.cpp
            src/dispatch/managed_opening_source_verifier.cpp
            src/dispatch/managed_opening_provenance_producer.cpp
            src/dispatch/managed_request_binding.cpp)
target_include_directories(mt5bridge_journal PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_include_directories(mt5bridge_journal PRIVATE
    ${PROJECT_SOURCE_DIR}/src)
if(MSVC)
    target_compile_options(mt5bridge_journal PRIVATE /W4 /WX)
endif()
if(WIN32)
    target_link_libraries(mt5bridge_journal PUBLIC bcrypt)
endif()
add_library(mt5bridge::journal ALIAS mt5bridge_journal)
set_target_properties(mt5bridge_journal PROPERTIES EXPORT_NAME journal)

# Private execution seam for the future Python/terminal adapter.  It is kept
# separate from the exported client and journal targets so no unmanaged send
# function becomes part of the consumer SDK.
add_library(mt5bridge_one_shot_backend STATIC
            src/dispatch/one_shot_backend.cpp)
target_include_directories(mt5bridge_one_shot_backend PRIVATE
                           ${PROJECT_SOURCE_DIR}/include
                           ${PROJECT_SOURCE_DIR}/src)
add_library(mt5bridge::one_shot_backend ALIAS mt5bridge_one_shot_backend)

# Private runtime admission lanes keep trade-critical calls from waiting
# behind an unbounded queue of market-data work without changing the public ABI.
add_library(mt5bridge_runtime_lane STATIC src/runtime/runtime_lane.cpp)
target_include_directories(mt5bridge_runtime_lane PRIVATE
                           ${PROJECT_SOURCE_DIR}/src)
add_library(mt5bridge::runtime_lane ALIAS mt5bridge_runtime_lane)

# Private logical managed-trade state stays separate from the public SDK and
# from the CPython-backed transport.  It owns durable lifecycle decisions but
# performs no broker or interpreter calls.
add_library(mt5bridge_managed_trade STATIC src/trade/managed_trade.cpp)
target_include_directories(mt5bridge_managed_trade PRIVATE
                           ${PROJECT_SOURCE_DIR}/src)
add_library(mt5bridge::managed_trade ALIAS mt5bridge_managed_trade)

# Private owner-loop orchestration composes managed logical state with the
# durable journal, admission barrier, and one-shot backend.  It remains
# Python-free and exposes no public send API.
add_library(mt5bridge_managed_trade_owner STATIC
            src/dispatch/managed_ownership.cpp
            src/dispatch/managed_trade_owner.cpp)
target_include_directories(mt5bridge_managed_trade_owner PRIVATE
                           ${PROJECT_SOURCE_DIR}/include
                           ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(mt5bridge_managed_trade_owner PRIVATE
                      mt5bridge::managed_trade mt5bridge::journal
                      mt5bridge::one_shot_backend)
add_library(mt5bridge::managed_trade_owner ALIAS mt5bridge_managed_trade_owner)

# Private startup recovery orchestration remains Python-free and does not expose
# a broker-send API. Callers supply observation and normal admission steps.
add_library(mt5bridge_private_owner_loop STATIC
            src/dispatch/private_owner_loop.cpp)
target_include_directories(mt5bridge_private_owner_loop PRIVATE
                           ${PROJECT_SOURCE_DIR}/include
                           ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(mt5bridge_private_owner_loop PRIVATE mt5bridge::journal)
add_library(mt5bridge::private_owner_loop ALIAS mt5bridge_private_owner_loop)

# Private caller-driven OPEN composition. No exported ABI or broker-call surface.
add_library(mt5bridge_private_trade_manager STATIC
            src/dispatch/private_trade_manager.cpp)
target_include_directories(mt5bridge_private_trade_manager PRIVATE
                           ${PROJECT_SOURCE_DIR}/include
                           ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(mt5bridge_private_trade_manager PRIVATE
                      mt5bridge::managed_trade_owner
                      mt5bridge::private_owner_loop)
add_library(mt5bridge::private_trade_manager ALIAS mt5bridge_private_trade_manager)

# Pure checks; only the runtime-owned typed factory consumes them, not the manager.
add_library(mt5bridge_typed_managed_open_validation STATIC
            src/dispatch/typed_managed_open_validation.cpp)
target_include_directories(mt5bridge_typed_managed_open_validation PRIVATE
                           ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(mt5bridge_typed_managed_open_validation PRIVATE mt5bridge::client)

if(BUILD_TESTING)
    target_compile_definitions(mt5bridge_journal PRIVATE MT5BRIDGE_LEASE_TEST_HOOKS)
    target_compile_definitions(mt5bridge_managed_trade_owner PRIVATE MT5BRIDGE_LEASE_TEST_HOOKS)
    add_executable(mt5bridge_quote_clock_test tests/quote_clock_test.cpp)
    target_link_libraries(mt5bridge_quote_clock_test PRIVATE mt5bridge::client)
    target_include_directories(mt5bridge_quote_clock_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
    if(MSVC)
        target_compile_options(mt5bridge_quote_clock_test PRIVATE /W4 /WX /permissive-)
    endif()
    add_test(NAME mt5bridge_quote_clock COMMAND mt5bridge_quote_clock_test)

    add_executable(mt5bridge_reconciliation_graph_test tests/reconciliation_graph_test.cpp)
    target_link_libraries(mt5bridge_reconciliation_graph_test PRIVATE mt5bridge::client)
    add_test(NAME mt5bridge_reconciliation_graph
             COMMAND mt5bridge_reconciliation_graph_test)
    add_executable(mt5bridge_observation_graph_link_smoke
                   tests/observation_graph_link_smoke.cpp)
    target_link_libraries(mt5bridge_observation_graph_link_smoke PRIVATE mt5bridge::client)
    add_test(NAME mt5bridge_observation_graph_link_smoke
             COMMAND mt5bridge_observation_graph_link_smoke)
    add_executable(mt5bridge_reconciliation_engine_test
                   tests/reconciliation_engine_test.cpp)
    target_link_libraries(mt5bridge_reconciliation_engine_test PRIVATE mt5bridge::client)
    add_test(NAME mt5bridge_reconciliation_engine
             COMMAND mt5bridge_reconciliation_engine_test)
    add_executable(mt5bridge_reconciliation_coordinator_test
                   tests/reconciliation_coordinator_test.cpp)
    target_link_libraries(mt5bridge_reconciliation_coordinator_test PRIVATE mt5bridge::client)
    add_test(NAME mt5bridge_reconciliation_coordinator
             COMMAND mt5bridge_reconciliation_coordinator_test)
    add_executable(mt5bridge_reconciliation_worker_test
                   tests/reconciliation_worker_test.cpp)
    target_link_libraries(mt5bridge_reconciliation_worker_test PRIVATE mt5bridge::client)
    add_test(NAME mt5bridge_reconciliation_worker
             COMMAND mt5bridge_reconciliation_worker_test)
    add_executable(mt5bridge_operation_reconciliation_worker_test
                   tests/operation_reconciliation_worker_test.cpp)
    target_link_libraries(mt5bridge_operation_reconciliation_worker_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_operation_reconciliation_worker
             COMMAND mt5bridge_operation_reconciliation_worker_test)
    add_executable(mt5bridge_environment_consistency_test
                   tests/environment_consistency_test.cpp)
    target_link_libraries(mt5bridge_environment_consistency_test PRIVATE mt5bridge::client)
    add_test(NAME mt5bridge_environment_consistency
             COMMAND mt5bridge_environment_consistency_test)
    add_executable(mt5bridge_dispatch_journal_test
                   tests/dispatch_journal_test.cpp)
    target_link_libraries(mt5bridge_dispatch_journal_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_dispatch_journal
             COMMAND mt5bridge_dispatch_journal_test)
    add_executable(mt5bridge_file_journal_store_test
                   tests/file_journal_store_test.cpp)
    target_include_directories(mt5bridge_file_journal_store_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_file_journal_store_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_file_journal_store
             COMMAND mt5bridge_file_journal_store_test)
    add_executable(mt5bridge_broker_reversal_store_test
                   tests/broker_reversal_store_test.cpp)
    target_link_libraries(mt5bridge_broker_reversal_store_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_broker_reversal_store
             COMMAND mt5bridge_broker_reversal_store_test)
    add_executable(mt5bridge_broker_reversal_reconciliation_test
                   tests/broker_reversal_reconciliation_test.cpp)
    target_link_libraries(mt5bridge_broker_reversal_reconciliation_test PRIVATE
                          mt5bridge::client)
    add_test(NAME mt5bridge_broker_reversal_reconciliation
             COMMAND mt5bridge_broker_reversal_reconciliation_test)
    add_executable(mt5bridge_broker_allocation_envelope_store_test
                   tests/broker_allocation_envelope_store_test.cpp)
    target_link_libraries(mt5bridge_broker_allocation_envelope_store_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_broker_allocation_envelope_store
             COMMAND mt5bridge_broker_allocation_envelope_store_test)
    add_executable(mt5bridge_managed_ownership_basis_store_test
                   tests/managed_ownership_basis_store_test.cpp)
    target_link_libraries(mt5bridge_managed_ownership_basis_store_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_managed_ownership_basis_store
             COMMAND mt5bridge_managed_ownership_basis_store_test)
    add_executable(mt5bridge_managed_deal_settlement_store_test
                   tests/managed_deal_settlement_store_test.cpp)
    target_include_directories(mt5bridge_managed_deal_settlement_store_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_deal_settlement_store_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_managed_deal_settlement_store
             COMMAND mt5bridge_managed_deal_settlement_store_test)
    add_executable(mt5bridge_managed_settlement_preparation_store_test
                   tests/managed_settlement_preparation_store_test.cpp)
    target_include_directories(mt5bridge_managed_settlement_preparation_store_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_settlement_preparation_store_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_managed_settlement_preparation_store
             COMMAND mt5bridge_managed_settlement_preparation_store_test)
    add_executable(mt5bridge_managed_broker_volume_mapping_test
                   tests/managed_broker_volume_mapping_test.cpp)
    target_link_libraries(mt5bridge_managed_broker_volume_mapping_test PRIVATE
                          mt5bridge::client)
    add_test(NAME mt5bridge_managed_broker_volume_mapping
             COMMAND mt5bridge_managed_broker_volume_mapping_test)
    add_executable(mt5bridge_managed_broker_volume_admission_test
                   tests/managed_broker_volume_admission_test.cpp)
    target_include_directories(mt5bridge_managed_broker_volume_admission_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_broker_volume_admission_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_managed_broker_volume_admission
             COMMAND mt5bridge_managed_broker_volume_admission_test)
    add_executable(mt5bridge_managed_inout_close_delta_candidate_test
                   tests/managed_inout_close_delta_candidate_test.cpp)
    target_include_directories(mt5bridge_managed_inout_close_delta_candidate_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_inout_close_delta_candidate_test PRIVATE
                          mt5bridge::client mt5bridge::managed_trade)
    add_test(NAME mt5bridge_managed_inout_close_delta_candidate
             COMMAND mt5bridge_managed_inout_close_delta_candidate_test)
    add_executable(mt5bridge_managed_close_attribution_contract_test
                   tests/managed_close_attribution_contract_test.cpp)
    target_include_directories(mt5bridge_managed_close_attribution_contract_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_close_attribution_contract_test PRIVATE
                          mt5bridge::client mt5bridge::managed_trade)
    add_test(NAME mt5bridge_managed_close_attribution_contract
             COMMAND mt5bridge_managed_close_attribution_contract_test)
    add_executable(mt5bridge_managed_opening_provenance_contract_test
                   tests/managed_opening_provenance_contract_test.cpp)
    target_include_directories(mt5bridge_managed_opening_provenance_contract_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/include
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_opening_provenance_contract_test PRIVATE
                          mt5bridge::client)
    add_test(NAME mt5bridge_managed_opening_provenance_contract
             COMMAND mt5bridge_managed_opening_provenance_contract_test)
    add_executable(mt5bridge_managed_opening_quantity_contract_test
                   tests/managed_opening_quantity_contract_test.cpp)
    target_include_directories(mt5bridge_managed_opening_quantity_contract_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_opening_quantity_contract_test PRIVATE
                          mt5bridge::client)
    add_test(NAME mt5bridge_managed_opening_quantity_contract
             COMMAND mt5bridge_managed_opening_quantity_contract_test)
    add_executable(mt5bridge_typed_managed_open_validation_test
                   tests/typed_managed_open_validation_test.cpp)
    target_include_directories(mt5bridge_typed_managed_open_validation_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_typed_managed_open_validation_test PRIVATE
                          mt5bridge_typed_managed_open_validation mt5bridge::client)
    add_test(NAME mt5bridge_typed_managed_open_validation
             COMMAND mt5bridge_typed_managed_open_validation_test)
    add_executable(mt5bridge_managed_opening_execution_evidence_test
                   tests/managed_opening_execution_evidence_test.cpp)
    target_include_directories(mt5bridge_managed_opening_execution_evidence_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/include
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_opening_execution_evidence_test PRIVATE
                          mt5bridge::client)
    add_test(NAME mt5bridge_managed_opening_execution_evidence
             COMMAND mt5bridge_managed_opening_execution_evidence_test)
    add_executable(mt5bridge_managed_opening_fact_store_test
                   tests/managed_opening_fact_store_test.cpp)
    target_include_directories(mt5bridge_managed_opening_fact_store_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/include
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_opening_fact_store_test PRIVATE
                          mt5bridge::journal)
    add_test(NAME mt5bridge_managed_opening_fact_store
             COMMAND mt5bridge_managed_opening_fact_store_test)
    add_executable(mt5bridge_managed_opening_source_verifier_test
                   tests/managed_opening_source_verifier_test.cpp)
    target_include_directories(mt5bridge_managed_opening_source_verifier_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/include
                               ${PROJECT_SOURCE_DIR}/src
                               ${PROJECT_SOURCE_DIR}/tests)
    target_link_libraries(mt5bridge_managed_opening_source_verifier_test PRIVATE
                          mt5bridge::journal mt5bridge::one_shot_backend)
    add_test(NAME mt5bridge_managed_opening_source_verifier
             COMMAND mt5bridge_managed_opening_source_verifier_test)
    add_executable(mt5bridge_managed_opening_allocation_store_test
                   tests/managed_opening_allocation_store_test.cpp)
    target_include_directories(mt5bridge_managed_opening_allocation_store_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/include
                               ${PROJECT_SOURCE_DIR}/src
                               ${PROJECT_SOURCE_DIR}/tests)
    target_link_libraries(mt5bridge_managed_opening_allocation_store_test PRIVATE
                          mt5bridge::journal)
    add_test(NAME mt5bridge_managed_opening_allocation_store
             COMMAND mt5bridge_managed_opening_allocation_store_test)
    add_executable(mt5bridge_managed_allocation_store_test
                   tests/managed_allocation_store_test.cpp)
    target_link_libraries(mt5bridge_managed_allocation_store_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_managed_allocation_store
             COMMAND mt5bridge_managed_allocation_store_test)
    add_executable(mt5bridge_dispatch_admission_header_only_test
                   tests/dispatch_admission_header_only_test.cpp)
    target_link_libraries(mt5bridge_dispatch_admission_header_only_test PRIVATE
                          mt5bridge::client)
    add_test(NAME mt5bridge_dispatch_admission_header_only
             COMMAND mt5bridge_dispatch_admission_header_only_test)
    add_executable(mt5bridge_header_umbrellas_test
                   tests/header_umbrellas_test.cpp)
    target_link_libraries(mt5bridge_header_umbrellas_test PRIVATE
                          mt5bridge::client mt5bridge::journal)
    add_test(NAME mt5bridge_header_umbrellas
             COMMAND mt5bridge_header_umbrellas_test)
    # Compile each installed entry on its own. No private include directories,
    # unity build or umbrella prefix may supply a missing dependency.
    file(GLOB_RECURSE sdk_headers CONFIGURE_DEPENDS RELATIVE "${PROJECT_SOURCE_DIR}/include"
         "include/*.h" "include/*.hpp")
    add_library(mt5bridge_isolated_headers OBJECT)
    target_link_libraries(mt5bridge_isolated_headers PRIVATE mt5bridge::client)
    set_target_properties(mt5bridge_isolated_headers PROPERTIES UNITY_BUILD OFF)
    foreach(header IN LISTS sdk_headers)
        string(REPLACE "/" "_" probe "${header}")
        set(stem "${CMAKE_CURRENT_BINARY_DIR}/probes/${probe}")
        file(GENERATE OUTPUT "${stem}.cpp" CONTENT "#include <${header}>\n")
        target_sources(mt5bridge_isolated_headers PRIVATE "${stem}.cpp")
        if(header MATCHES "[.]h$")
            file(GENERATE OUTPUT "${stem}.c" CONTENT "#include <${header}>\n")
            target_sources(mt5bridge_isolated_headers PRIVATE "${stem}.c")
        endif()
    endforeach()
    if(MSVC)
        target_compile_options(mt5bridge_isolated_headers PRIVATE /W4 /WX
            $<$<COMPILE_LANGUAGE:CXX>:/permissive->)
    endif()

    add_executable(mt5bridge_header_self_containment_test
                   tests/header_self_containment_main.cpp
                   tests/header_self_containment_market_common.c
                   tests/header_self_containment_market_ticks.c
                   tests/header_self_containment_market_rates.c
                   tests/header_self_containment_market_realtime.c
                   tests/header_self_containment_trade_common.c
                   tests/header_self_containment_trade_account.c
                   tests/header_self_containment_trade_symbol.c
                   tests/header_self_containment_trade_order_check.c
                   tests/header_self_containment_trade_orders.c
                   tests/header_self_containment_trade_positions.c
                   tests/header_self_containment_trade_deals.c
                   tests/header_self_containment_manager_types.cpp
                   tests/header_self_containment_reconciliation_graph.cpp
                   tests/header_self_containment_reconciliation_engine.cpp
                   tests/header_self_containment_reconciliation_coordinator.cpp
                   tests/header_self_containment_observation_coordinator.cpp
                   tests/header_self_containment_client_observation_provider.cpp
                   tests/header_self_containment_reconciliation_worker.cpp
                   tests/header_self_containment_dispatch_operation_worker.cpp
                   tests/header_self_containment_dispatch_operation_recovery.cpp
                   tests/header_self_containment_dispatch_journal_store.cpp
                   tests/header_self_containment_dispatch_broker_reversal.cpp
                   tests/header_self_containment_dispatch_broker_reversal_reconciliation.cpp
                   tests/header_self_containment_dispatch_broker_allocation_envelope.cpp
                   tests/header_self_containment_dispatch_managed_ownership_basis.cpp
                   tests/header_self_containment_dispatch_managed_deal_settlement.cpp
                   tests/header_self_containment_dispatch_managed_broker_volume_mapping.cpp
                   tests/header_self_containment_dispatch_managed_broker_volume_admission.cpp
                   tests/header_self_containment_dispatch_lease.cpp
                   tests/header_self_containment_dispatch_admission.cpp
                   tests/header_self_containment_dispatch_managed_allocation.cpp
                   tests/header_self_containment_dispatch_managed_settlement_preparation.cpp
                   tests/header_self_containment_dispatch_managed_staged_allocation_admission.cpp
                   tests/header_self_containment_file_managed_allocation_store.cpp
                   tests/header_self_containment_environment_consistency.cpp
                   tests/header_self_containment_dispatch_journal.cpp
                   tests/header_self_containment_file_journal_store.cpp
                   tests/header_self_containment_file_managed_deal_settlement_store.cpp
                   tests/header_self_containment_file_managed_settlement_preparation_store.cpp
                   tests/header_self_containment_dispatch_managed_opening_allocation.cpp
                   tests/header_self_containment_dispatch_managed_opening_provenance_producer.cpp)
    target_link_libraries(mt5bridge_header_self_containment_test PRIVATE
                          mt5bridge::client)
    target_include_directories(mt5bridge_header_self_containment_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    add_test(NAME mt5bridge_header_self_containment
             COMMAND mt5bridge_header_self_containment_test)
    add_executable(mt5bridge_one_shot_backend_test
                   tests/one_shot_backend_test.cpp)
    target_include_directories(mt5bridge_one_shot_backend_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_one_shot_backend_test PRIVATE
                          mt5bridge::client mt5bridge::journal
                          mt5bridge::one_shot_backend)
    add_test(NAME mt5bridge_one_shot_backend
             COMMAND mt5bridge_one_shot_backend_test)
    add_executable(mt5bridge_runtime_lane_test
                   tests/runtime_lane_test.cpp)
    target_include_directories(mt5bridge_runtime_lane_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_runtime_lane_test PRIVATE mt5bridge::runtime_lane)
    add_test(NAME mt5bridge_runtime_lane
             COMMAND mt5bridge_runtime_lane_test)
    add_executable(mt5bridge_managed_trade_state_test
                   tests/managed_trade_state_test.cpp)
    target_include_directories(mt5bridge_managed_trade_state_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_trade_state_test PRIVATE
                          mt5bridge::managed_trade)
    add_test(NAME mt5bridge_managed_trade_state
             COMMAND mt5bridge_managed_trade_state_test)
    add_executable(mt5bridge_managed_trade_owner_test
                   tests/managed_trade_owner_test.cpp)
    target_include_directories(mt5bridge_managed_trade_owner_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/include
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_managed_trade_owner_test PRIVATE
                          mt5bridge::managed_trade_owner
                          mt5bridge::private_trade_manager)
    add_test(NAME mt5bridge_managed_trade_owner
             COMMAND mt5bridge_managed_trade_owner_test)
    add_executable(mt5bridge_private_trade_manager_concurrency_test
                   tests/private_trade_manager_concurrency_test.cpp)
    target_include_directories(mt5bridge_private_trade_manager_concurrency_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/include
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_private_trade_manager_concurrency_test PRIVATE
                          mt5bridge::managed_trade_owner
                          mt5bridge::private_trade_manager)
    add_test(NAME mt5bridge_private_trade_manager_concurrency
             COMMAND mt5bridge_private_trade_manager_concurrency_test)
    set_tests_properties(mt5bridge_private_trade_manager_concurrency PROPERTIES TIMEOUT 30)
    add_executable(mt5bridge_private_owner_loop_test
                   tests/private_owner_loop_test.cpp)
    target_include_directories(mt5bridge_private_owner_loop_test PRIVATE
                               ${PROJECT_SOURCE_DIR}/include
                               ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(mt5bridge_private_owner_loop_test PRIVATE
                          mt5bridge::private_owner_loop mt5bridge::journal)
    add_test(NAME mt5bridge_private_owner_loop
             COMMAND mt5bridge_private_owner_loop_test)
endif()

if(MT5BRIDGE_BUILD_RUNTIME)
    find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter Development)
    if(NOT Python3_VERSION_MAJOR EQUAL 3 OR
       NOT Python3_VERSION_MINOR EQUAL 11)
        message(FATAL_ERROR
            "mt5bridge runtime currently requires CPython 3.11.x; "
            "selected ${Python3_VERSION} at ${Python3_EXECUTABLE}")
    endif()
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -c
                "import sys; print(sys.base_prefix)"
        RESULT_VARIABLE MT5BRIDGE_PYTHON_BASE_PREFIX_RESULT
        OUTPUT_VARIABLE MT5BRIDGE_PYTHON_BASE_PREFIX
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(MT5BRIDGE_PYTHON_BASE_PREFIX_RESULT EQUAL 0 AND
       EXISTS "${MT5BRIDGE_PYTHON_BASE_PREFIX}/Lib")
        set(MT5BRIDGE_PYTHON_HOME "${MT5BRIDGE_PYTHON_BASE_PREFIX}")
    else()
        get_filename_component(MT5BRIDGE_PYTHON_HOME
                               "${Python3_EXECUTABLE}" DIRECTORY)
    endif()

    add_library(mt5_bridge SHARED
                src/bridge/mt5_bridge.cpp
                src/runtime/call_admission.cpp
                src/market/python_market.cpp
                src/market/history.cpp
                src/market/subscriptions.cpp
                src/bridge/manager_api.cpp
                src/trade/managed_worker.cpp
                src/trade/managed_session.cpp
                src/trade/managed_runtime.cpp
                src/trade/managed_open_capability_collector.cpp
                src/trade/canonical_managed_request.cpp
                src/trade/python_dispatch_transport.cpp)
    target_include_directories(mt5_bridge PRIVATE
                               ${PROJECT_SOURCE_DIR}/include
                               ${PROJECT_SOURCE_DIR}/src)
    target_compile_definitions(mt5_bridge PRIVATE MT5BRIDGE_BUILD_DLL)
    target_link_libraries(mt5_bridge PRIVATE Python3::Python mt5bridge::runtime_lane
                                            mt5bridge::journal
                                            mt5bridge::private_trade_manager
                                            mt5bridge_typed_managed_open_validation)
    if(MSVC)
        set_source_files_properties(src/trade/managed_open_capability_collector.cpp
                                    src/bridge/mt5_bridge.cpp
                                    src/runtime/call_admission.cpp
                                    src/market/python_market.cpp
                                    src/market/history.cpp
                                    src/market/subscriptions.cpp
                                    src/bridge/manager_api.cpp
                                    src/trade/managed_worker.cpp
                                    src/trade/managed_trade.cpp
                                    src/dispatch/private_owner_loop.cpp
                                    src/dispatch/typed_managed_open_validation.cpp
                                    tests/typed_managed_open_validation_test.cpp
                                    src/trade/managed_session.cpp
                                    src/trade/managed_runtime.cpp
                                    src/trade/canonical_managed_request.cpp
                                    src/trade/python_dispatch_transport.cpp
                                    src/dispatch/managed_trade_owner.cpp
                                    src/dispatch/managed_ownership.cpp
                                    src/dispatch/private_trade_manager.cpp
                                    tests/file_journal_store_test.cpp
                                    tests/managed_trade_python_integration_test.cpp
                                    PROPERTIES COMPILE_OPTIONS "/W4;/WX")
    endif()
    set(MT5BRIDGE_PYTHON_RUNTIME_RELEASE
        "${MT5BRIDGE_PYTHON_HOME}/python${Python3_VERSION_MAJOR}${Python3_VERSION_MINOR}.dll")
    if(NOT EXISTS "${MT5BRIDGE_PYTHON_RUNTIME_RELEASE}")
        get_target_property(MT5BRIDGE_PYTHON_RUNTIME_RELEASE
                            Python3::Python IMPORTED_LOCATION_RELEASE)
        if(NOT MT5BRIDGE_PYTHON_RUNTIME_RELEASE)
            get_target_property(MT5BRIDGE_PYTHON_RUNTIME_RELEASE
                                Python3::Python IMPORTED_LOCATION)
        endif()
    endif()
    if(MT5BRIDGE_PYTHON_RUNTIME_RELEASE)
        add_custom_command(TARGET mt5_bridge POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${MT5BRIDGE_PYTHON_RUNTIME_RELEASE}"
                    "$<TARGET_FILE_DIR:mt5_bridge>"
            COMMENT "Staging the Python runtime beside mt5_bridge.dll")
    endif()

    if(BUILD_TESTING)
        target_compile_definitions(mt5_bridge PRIVATE MT5BRIDGE_INTERNAL_TESTING)
        add_executable(mt5bridge_managed_session_test tests/managed_session_test.cpp)
        target_compile_definitions(mt5bridge_managed_session_test PRIVATE MT5BRIDGE_INTERNAL_TESTING)
        target_include_directories(mt5bridge_managed_session_test PRIVATE
                                   ${PROJECT_SOURCE_DIR}/src)
        target_link_libraries(mt5bridge_managed_session_test PRIVATE
                              mt5_bridge mt5bridge::private_trade_manager mt5bridge::client Python3::Python)
        if(MSVC)
            target_compile_options(mt5bridge_managed_session_test PRIVATE /W4 /WX)
        endif()
        add_test(NAME mt5bridge_managed_session
                 COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/managed_session_test.py"
                         "$<TARGET_FILE:mt5bridge_managed_session_test>" "${MT5BRIDGE_PYTHON_HOME}")
        set_tests_properties(mt5bridge_managed_session PROPERTIES TIMEOUT 150)
        add_test(NAME mt5bridge_managed_order_first
                 COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/managed_session_test.py"
                         "$<TARGET_FILE:mt5bridge_managed_session_test>" "${MT5BRIDGE_PYTHON_HOME}" order-first)
        set_tests_properties(mt5bridge_managed_order_first PROPERTIES TIMEOUT 150)
        add_test(NAME mt5bridge_managed_account_replay
                 COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/managed_session_test.py"
                         "$<TARGET_FILE:mt5bridge_managed_session_test>" "${MT5BRIDGE_PYTHON_HOME}" account-replay)
        set_tests_properties(mt5bridge_managed_account_replay PROPERTIES TIMEOUT 150)
        add_test(NAME mt5bridge_managed_disputed_zero
                 COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/managed_session_test.py"
                         "$<TARGET_FILE:mt5bridge_managed_session_test>" "${MT5BRIDGE_PYTHON_HOME}" disputed-zero)
        set_tests_properties(mt5bridge_managed_disputed_zero PROPERTIES TIMEOUT 150)
        add_test(NAME mt5bridge_managed_evidence
                 COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/managed_session_test.py"
                         "$<TARGET_FILE:mt5bridge_managed_session_test>" "${MT5BRIDGE_PYTHON_HOME}" evidence-core)
        add_test(NAME mt5bridge_managed_interrupted_removals
                 COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/managed_session_test.py"
                         "$<TARGET_FILE:mt5bridge_managed_session_test>" "${MT5BRIDGE_PYTHON_HOME}" interrupted-removals)
        set_tests_properties(mt5bridge_managed_evidence mt5bridge_managed_interrupted_removals
                             PROPERTIES TIMEOUT 150)
        add_test(NAME mt5bridge_managed_execution
                 COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/managed_session_test.py"
                         "$<TARGET_FILE:mt5bridge_managed_session_test>" "${MT5BRIDGE_PYTHON_HOME}" execution)
        set_tests_properties(mt5bridge_managed_execution PROPERTIES TIMEOUT 150)
        add_test(NAME mt5bridge_managed_cancellation
                 COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/managed_session_test.py"
                         "$<TARGET_FILE:mt5bridge_managed_session_test>" "${MT5BRIDGE_PYTHON_HOME}" cancel)
        set_tests_properties(mt5bridge_managed_cancellation PROPERTIES TIMEOUT 150)
        add_test(NAME mt5bridge_market_sdk
                 COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/market_sdk_test.py"
                         "${CMAKE_BINARY_DIR}" "$<CONFIG>" "${MT5BRIDGE_PYTHON_HOME}"
                         "${CMAKE_GENERATOR}" "${CMAKE_GENERATOR_PLATFORM}")
        set_tests_properties(mt5bridge_market_sdk PROPERTIES TIMEOUT 180)
        add_test(NAME mt5bridge_managed_sdk
                 COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/managed_sdk_test.py"
                         --install "${CMAKE_BINARY_DIR}" "$<CONFIG>" "${MT5BRIDGE_PYTHON_HOME}"
                         "${CMAKE_GENERATOR}" "${CMAKE_GENERATOR_PLATFORM}"
                         "$<TARGET_FILE:mt5bridge_managed_session_test>")
        set_tests_properties(mt5bridge_managed_sdk PROPERTIES TIMEOUT 240)
        add_executable(mt5bridge_typed_managed_open_request_test
                       tests/typed_managed_open_request_test.cpp)
        target_compile_definitions(mt5bridge_typed_managed_open_request_test PRIVATE
                                   MT5BRIDGE_INTERNAL_TESTING)
        target_include_directories(mt5bridge_typed_managed_open_request_test PRIVATE
                                   ${PROJECT_SOURCE_DIR}/src)
        target_link_libraries(mt5bridge_typed_managed_open_request_test PRIVATE
                              mt5_bridge mt5bridge::journal mt5bridge::private_owner_loop Python3::Python)
        if(MSVC)
            target_compile_options(mt5bridge_typed_managed_open_request_test PRIVATE /W4 /WX)
        endif()
        add_test(NAME mt5bridge_typed_managed_open_request
                 COMMAND ${CMAKE_COMMAND} -E env
                         "PYTHONPATH=${PROJECT_SOURCE_DIR}/tests/fake_capability_mt5_module"
                         "PYTHONHOME=${MT5BRIDGE_PYTHON_HOME}"
                         "PATH=${MT5BRIDGE_PYTHON_HOME};$<TARGET_FILE_DIR:mt5_bridge>;$ENV{PATH}"
                         "$<TARGET_FILE:mt5bridge_typed_managed_open_request_test>")
        set_tests_properties(mt5bridge_typed_managed_open_request PROPERTIES
                             WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 60)
        add_executable(mt5bridge_managed_open_capability_collector_test
                       tests/managed_open_capability_collector_test.cpp)
        target_compile_definitions(mt5bridge_managed_open_capability_collector_test PRIVATE
                                   MT5BRIDGE_INTERNAL_TESTING)
        target_include_directories(mt5bridge_managed_open_capability_collector_test PRIVATE
                                   ${PROJECT_SOURCE_DIR}/src)
        target_link_libraries(mt5bridge_managed_open_capability_collector_test PRIVATE
                              mt5_bridge mt5bridge::journal Python3::Python)
        if(MSVC)
            target_compile_options(mt5bridge_managed_open_capability_collector_test PRIVATE /W4 /WX)
        endif()
        add_test(NAME mt5bridge_managed_open_capability_collector
                 COMMAND ${CMAKE_COMMAND} -E env
                         "PYTHONPATH=${PROJECT_SOURCE_DIR}/tests/fake_capability_mt5_module"
                         "PYTHONHOME=${MT5BRIDGE_PYTHON_HOME}"
                         "PATH=${MT5BRIDGE_PYTHON_HOME};$<TARGET_FILE_DIR:mt5_bridge>;$ENV{PATH}"
                         "$<TARGET_FILE:mt5bridge_managed_open_capability_collector_test>")
        set_tests_properties(mt5bridge_managed_open_capability_collector PROPERTIES
                             WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 60)
        add_executable(mt5bridge_c_header_compile tests/abi_compile_test.c)
        target_include_directories(mt5bridge_c_header_compile PRIVATE ${PROJECT_SOURCE_DIR}/include)
        add_test(NAME mt5bridge_c_header_compile COMMAND mt5bridge_c_header_compile)
        add_test(NAME mt5bridge_runtime_preparer
                 COMMAND ${Python3_EXECUTABLE} -m unittest tests.test_prepare_py_runtime -v)
        set_tests_properties(mt5bridge_runtime_preparer PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
        add_executable(mt5bridge_owned_runtime_smoke tests/owned_runtime_smoke.cpp)
        target_link_libraries(mt5bridge_owned_runtime_smoke PRIVATE mt5bridge::client)
        add_executable(mt5bridge_owned_realtime_smoke tests/owned_realtime_smoke.cpp)
        target_link_libraries(mt5bridge_owned_realtime_smoke PRIVATE mt5bridge::client)
        set(MT5BRIDGE_PYTHON_RUNTIME_DIRS "${Python3_RUNTIME_LIBRARY_DIRS}")
        if(NOT MT5BRIDGE_PYTHON_RUNTIME_DIRS)
            get_filename_component(MT5BRIDGE_PYTHON_RUNTIME_DIRS
                                   "${Python3_EXECUTABLE}" DIRECTORY)
        endif()
        list(GET MT5BRIDGE_PYTHON_RUNTIME_DIRS 0 MT5BRIDGE_PYTHON_RUNTIME_DIR)
        set(MT5BRIDGE_TEST_PATH
            "${MT5BRIDGE_PYTHON_HOME};${MT5BRIDGE_PYTHON_RUNTIME_DIR};$ENV{PATH}")
        add_test(
            NAME mt5bridge_owned_runtime
            COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${PROJECT_SOURCE_DIR}/tests/fake_lifecycle_module"
                    "PYTHONHOME=${MT5BRIDGE_PYTHON_HOME}"
                    "PATH=${MT5BRIDGE_TEST_PATH}"
                    "$<TARGET_FILE:mt5bridge_owned_runtime_smoke>"
                    "$<TARGET_FILE:mt5_bridge>"
        )
        set_tests_properties(mt5bridge_owned_runtime PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        add_test(
            NAME mt5bridge_owned_realtime
            COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${PROJECT_SOURCE_DIR}/tests/fake_mt5_module"
                    "PYTHONHOME=${MT5BRIDGE_PYTHON_HOME}"
                    "PATH=${MT5BRIDGE_TEST_PATH}"
                    "$<TARGET_FILE:mt5bridge_owned_realtime_smoke>"
                    "$<TARGET_FILE:mt5_bridge>"
        )
        set_tests_properties(mt5bridge_owned_realtime PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        add_test(
            NAME mt5bridge_fake_runtime
            COMMAND ${CMAKE_COMMAND} -E env
                    "MT5BRIDGE_DLL=$<TARGET_FILE:mt5_bridge>"
                    "${Python3_EXECUTABLE}" -m unittest tests.test_fake_mt5_runtime
                    tests.test_realtime_overlap tests.test_realtime_clock -v
        )
        set_tests_properties(mt5bridge_fake_runtime PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        add_executable(mt5bridge_managed_trade_python_integration_test
                       tests/managed_trade_python_integration_test.cpp
                       src/trade/python_dispatch_transport.cpp)
        target_include_directories(mt5bridge_managed_trade_python_integration_test PRIVATE
                                   ${PROJECT_SOURCE_DIR}/include
                                   ${PROJECT_SOURCE_DIR}/src)
        target_link_libraries(mt5bridge_managed_trade_python_integration_test PRIVATE
                              mt5bridge::managed_trade_owner
                              mt5bridge::private_owner_loop
                              mt5bridge::private_trade_manager Python3::Python)
        add_test(
            NAME mt5bridge_managed_trade_python_integration
            COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${PROJECT_SOURCE_DIR}/tests/fake_owner_mt5_module"
                    "PYTHONHOME=${MT5BRIDGE_PYTHON_HOME}"
                    "PATH=${MT5BRIDGE_PYTHON_HOME};$<TARGET_FILE_DIR:mt5bridge_managed_trade_python_integration_test>;$ENV{PATH}"
                    "$<TARGET_FILE:mt5bridge_managed_trade_python_integration_test>"
        )
        set_tests_properties(mt5bridge_managed_trade_python_integration PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        add_test(
            NAME mt5bridge_managed_trade_python_uncertain_restart
            COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${PROJECT_SOURCE_DIR}/tests/fake_owner_mt5_module"
                    "PYTHONHOME=${MT5BRIDGE_PYTHON_HOME}"
                    "PATH=${MT5BRIDGE_PYTHON_HOME};$<TARGET_FILE_DIR:mt5bridge_managed_trade_python_integration_test>;$ENV{PATH}"
                    "$<TARGET_FILE:mt5bridge_managed_trade_python_integration_test>"
                    "--uncertain-restart"
        )
        set_tests_properties(mt5bridge_managed_trade_python_uncertain_restart PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        add_test(
            NAME mt5bridge_managed_trade_python_open_restart
            COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${PROJECT_SOURCE_DIR}/tests/fake_owner_mt5_module"
                    "PYTHONHOME=${MT5BRIDGE_PYTHON_HOME}"
                    "PATH=${MT5BRIDGE_PYTHON_HOME};$<TARGET_FILE_DIR:mt5bridge_managed_trade_python_integration_test>;$ENV{PATH}"
                    "$<TARGET_FILE:mt5bridge_managed_trade_python_integration_test>"
                    "--open-restart"
        )
        set_tests_properties(mt5bridge_managed_trade_python_open_restart PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        add_test(
            NAME mt5bridge_managed_trade_python_open_restart_matrix
            COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${PROJECT_SOURCE_DIR}/tests/fake_owner_mt5_module"
                    "PYTHONHOME=${MT5BRIDGE_PYTHON_HOME}"
                    "PATH=${MT5BRIDGE_PYTHON_HOME};$<TARGET_FILE_DIR:mt5bridge_managed_trade_python_integration_test>;$ENV{PATH}"
                    "$<TARGET_FILE:mt5bridge_managed_trade_python_integration_test>"
                    "--open-restart-matrix"
        )
        set_tests_properties(mt5bridge_managed_trade_python_open_restart_matrix PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        add_test(
            NAME mt5bridge_managed_trade_python_prepared_restart
            COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${PROJECT_SOURCE_DIR}/tests/fake_owner_mt5_module"
                    "PYTHONHOME=${MT5BRIDGE_PYTHON_HOME}"
                    "PATH=${MT5BRIDGE_PYTHON_HOME};$<TARGET_FILE_DIR:mt5bridge_managed_trade_python_integration_test>;$ENV{PATH}"
                    "$<TARGET_FILE:mt5bridge_managed_trade_python_integration_test>"
                    "--open-restart-scenario=prepared"
        )
        set_tests_properties(mt5bridge_managed_trade_python_prepared_restart PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        add_executable(mt5bridge_managed_trade_python_negative_test
                       tests/managed_trade_python_negative_test.cpp
                       src/trade/python_dispatch_transport.cpp)
        target_include_directories(mt5bridge_managed_trade_python_negative_test PRIVATE
                                   ${PROJECT_SOURCE_DIR}/include
                                   ${PROJECT_SOURCE_DIR}/src)
        target_link_libraries(mt5bridge_managed_trade_python_negative_test PRIVATE
                              mt5bridge::managed_trade_owner Python3::Python)
        add_test(
            NAME mt5bridge_managed_trade_python_negative
            COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${PROJECT_SOURCE_DIR}/tests/fake_owner_mt5_module"
                    "PYTHONHOME=${MT5BRIDGE_PYTHON_HOME}"
                    "PATH=${MT5BRIDGE_PYTHON_HOME};$<TARGET_FILE_DIR:mt5bridge_managed_trade_python_negative_test>;$ENV{PATH}"
                    "$<TARGET_FILE:mt5bridge_managed_trade_python_negative_test>"
        )
        set_tests_properties(mt5bridge_managed_trade_python_negative PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        add_test(
            NAME mt5bridge_python_adapter
            COMMAND ${CMAKE_COMMAND} -E env
                    "PYTHONPATH=${PROJECT_SOURCE_DIR}/python"
                    "MT5BRIDGE_DLL=$<TARGET_FILE:mt5_bridge>"
                    "PATH=${MT5BRIDGE_PYTHON_RUNTIME_DIR};$<TARGET_FILE_DIR:mt5_bridge>;$ENV{PATH}"
                    "${Python3_EXECUTABLE}" -m unittest tests.test_python_adapter -v
        )
        set_tests_properties(mt5bridge_python_adapter PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        add_test(
            NAME mt5bridge_trade_observation
            COMMAND ${CMAKE_COMMAND} -E env
                    "MT5BRIDGE_DLL=$<TARGET_FILE:mt5_bridge>"
                    "${Python3_EXECUTABLE}" -m unittest tests.test_trade_observation -v
        )
        set_tests_properties(mt5bridge_trade_observation PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
    endif()
endif()

install(TARGETS mt5bridge_client mt5bridge_journal EXPORT mt5bridgeTargets
        ARCHIVE DESTINATION lib)
if(MT5BRIDGE_BUILD_RUNTIME)
    install(TARGETS mt5_bridge RUNTIME DESTINATION bin LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
endif()
install(DIRECTORY include/ DESTINATION include FILES_MATCHING
    PATTERN "*.h" PATTERN "*.hpp")
install(EXPORT mt5bridgeTargets NAMESPACE mt5bridge:: DESTINATION lib/cmake/mt5bridge)
include(CMakePackageConfigHelpers)
configure_package_config_file(
    "${PROJECT_SOURCE_DIR}/cmake/mt5bridgeConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/mt5bridgeConfig.cmake"
    INSTALL_DESTINATION lib/cmake/mt5bridge)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/mt5bridgeConfigVersion.cmake"
    VERSION 0.1.0 COMPATIBILITY SameMajorVersion)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/mt5bridgeConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/mt5bridgeConfigVersion.cmake"
    DESTINATION lib/cmake/mt5bridge)

if(BUILD_EXAMPLES)
    add_executable(managed_trade_example examples/managed_trade_example.cpp)
    target_link_libraries(managed_trade_example PRIVATE mt5bridge::client)
    if(MSVC)
        target_compile_options(managed_trade_example PRIVATE /W4 /WX /permissive-)
    endif()

    add_executable(usage_example examples/usage_example.cpp)
    target_link_libraries(usage_example PRIVATE mt5bridge::client)
    set_target_properties(usage_example PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY})

    add_executable(smoke_no_mt5 examples/smoke_no_mt5.cpp)
    target_link_libraries(smoke_no_mt5 PRIVATE mt5bridge::client)
    set_target_properties(smoke_no_mt5 PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY})

    add_executable(live_market_smoke examples/live_market_smoke.cpp)
    target_link_libraries(live_market_smoke PRIVATE mt5bridge::client)
    set_target_properties(live_market_smoke PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY})

    add_executable(trade_observation_example examples/trade_observation_example.cpp)
    target_link_libraries(trade_observation_example PRIVATE mt5bridge::client)
    set_target_properties(trade_observation_example PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY})
endif()
