add_executable(oly_tests
    support/quiet_debug.cpp
    support/thread_probe.cpp
    gate/test_gate_scan.cpp
    gate/test_module_status.cpp
    unit/test_ulid.cpp
    unit/test_key_order.cpp
    unit/test_obs_metrics.cpp
    unit/test_hash.cpp
    unit/test_codec.cpp
    unit/test_logdb.cpp
    unit/test_shared_journal.cpp
    unit/test_group_segment_log.cpp
    unit/test_compute_pool.cpp
    unit/test_http_provider.cpp
    unit/test_deliberation_offload.cpp
    unit/test_writer_pool.cpp
    unit/test_log_foundation.cpp
    unit/test_writer_lane.cpp
    unit/test_snapshot_writer.cpp
    unit/test_tool_executor.cpp
    unit/test_exec_contract.cpp
    unit/test_skill_prompt.cpp
    unit/test_builtin_tools.cpp
    unit/test_gateway_async.cpp
    unit/test_gateway_async_roundtrip.cpp
    unit/test_permissions.cpp
    unit/test_tick_wheel.cpp
    unit/test_lane_queue.cpp
    unit/test_loop_pool.cpp
    unit/test_session_router.cpp
    unit/test_single_source.cpp
    unit/test_scoring.cpp
    unit/test_prompt_board.cpp
    unit/test_admission.cpp
    unit/test_gateway.cpp
    unit/test_credential_pool.cpp
    unit/test_identity_shard.cpp
    unit/test_memory_store.cpp
    unit/test_memory_scope.cpp
    unit/test_budget_domain.cpp
    unit/test_timeline_domain.cpp
    unit/test_director_domain.cpp
    unit/test_autonomy.cpp
    unit/test_entitlement_domain.cpp
    unit/test_memory_identity.cpp
    unit/test_memory_versioned_review.cpp
    unit/test_memory_temporal.cpp
    unit/test_memory_view.cpp
    unit/test_memory_persist.cpp
    unit/test_memory_gc.cpp
    unit/test_fact_shape.cpp
    unit/test_memory_scale.cpp
    unit/test_memory_decay.cpp
    unit/test_quota.cpp
    unit/test_quota_tree.cpp
    unit/test_billing.cpp
    unit/test_gateway_billing.cpp
    unit/test_artifact.cpp
    unit/test_remote.cpp
    unit/test_seam.cpp
    unit/test_schedule.cpp
    unit/test_skill.cpp
    unit/test_sandbox.cpp
    unit/test_explain.cpp
    unit/test_replay_at.cpp
    unit/test_process.cpp
    unit/test_rcu_key_set.cpp
    unit/test_envelope_rollout.cpp
    unit/test_migrate_state.cpp
    unit/test_handoff.cpp
    unit/test_visit.cpp
    unit/test_world_ref.cpp
    unit/test_drain_polling.cpp
    unit/test_gateway_caps.cpp
    unit/test_relation.cpp
    unit/test_reflection.cpp
    unit/test_tier.cpp
    unit/test_rpc.cpp
    unit/test_rpc_tcp.cpp
    unit/test_rpc_tls.cpp
    unit/test_replica.cpp
    unit/test_lineage.cpp
    unit/test_config.cpp
    unit/test_values_mapping.cpp
    unit/test_event_projection.cpp
    unit/test_startup_config.cpp
    unit/test_server_bootstrap_config.cpp
    unit/test_task_worker_config.cpp
    unit/test_cell_text_task_config.cpp
    unit/test_outbound_http.cpp
    unit/test_process_supervisor.cpp
    unit/test_commit_batch_codec.cpp
    unit/test_cell_contract.cpp
    unit/test_command_identity.cpp
    unit/test_world_domain.cpp
    unit/test_scene_domain.cpp
    golden/test_replay_seed.cpp
    golden/test_session_e2e.cpp
    golden/test_turn_step_clock.cpp
    golden/test_presence.cpp
    golden/test_canon_switch.cpp
    golden/test_quota_admission.cpp
    golden/test_toolhost.cpp
    golden/test_tool_execution.cpp
    golden/test_compact_surface.cpp
    golden/test_snapshot_replay.cpp
    golden/test_snapshot_periodic.cpp
    golden/test_deliberation_e2e.cpp
    golden/test_autonomy_assembly.cpp
    golden/test_session_recover_host.cpp
    golden/test_scoring_snapshot.cpp
    golden/test_memory_wiring.cpp
    golden/test_reflection_runtime.cpp
    golden/test_async_tick_memory.cpp
    golden/test_memory_pipeline.cpp
    golden/test_memory_review.cpp
    golden/test_memory_dump_recover.cpp
    golden/test_director_rest_e2e.cpp
    golden/test_memory_quality.cpp
    golden/test_shadow_prepared.cpp
    golden/test_gate_ab.cpp
    golden/test_quota_loop.cpp
    golden/test_config_loop.cpp
    golden/test_director_loop.cpp
    golden/test_explain.cpp
    golden/test_anchor_drift.cpp
    golden/test_identity_live.cpp
    golden/test_host_smoke.cpp
    golden/test_group_host.cpp
    golden/test_session_migrate_host.cpp
    golden/test_s7_recover.cpp
    golden/test_beat_backpressure.cpp
    golden/test_identity_snapshot_ready.cpp
    golden/test_identity_authority.cpp
    golden/test_runtime_session_create.cpp
    golden/test_lineage_fork_e2e.cpp
    golden/test_tier_archive_e2e.cpp
    golden/test_service_token_e2e.cpp
    golden/test_replica_takeover_e2e.cpp
    golden/test_api_rate_e2e.cpp
    golden/test_closeout_e2e.cpp
    golden/test_handoff_e2e.cpp
    golden/test_visit_e2e.cpp
    golden/test_billing_e2e.cpp)
target_compile_features(oly_tests PRIVATE cxx_std_20)
target_link_libraries(oly_tests PRIVATE
    Oly::core
    Oly::obs
    Oly::seam
    Oly::skill
    Oly::sandbox
    Oly::lineage
    Oly::schedule
    Oly::codec
    Oly::events
    Oly::logdb
    Oly::process
    Oly::exec
    Oly::domain
    Oly::identity
    Oly::gateway
    Oly::memory
    Oly::budget
    Oly::timeline
    Oly::director
    Oly::entitlement
    Oly::relation
    Oly::reflection
    Oly::tier
    Oly::rpc
    Oly::quota
    Oly::billing
    Oly::config
    Oly::app
    Oly::artifact
    Oly::remote
    Oly::session
    Oly::cell
    Oly::world
    Oly::scene
    Oly::warnings
    Catch2::Catch2WithMain)
# support/ 下的共用头（memory_eval.hpp 等）：评测与回归闸共用一份实现。
target_include_directories(oly_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# 分片运行：每个 shard 是独立进程，既并行又隔离跨用例的全局/堆状态。
# Catch2 默认随机排序；若不固定 --order，--shard-count/--shard-index 在每个进程
# 会切分不同的随机列表，既可能重复也可能漏测。lex 排序给出稳定、可复现的覆盖。
set(OLY_TEST_SHARDS 16)
set(OLY_TEST_NAMES)
set(OLY_TEST_WORK_ROOT "${CMAKE_BINARY_DIR}/test-work")
file(MAKE_DIRECTORY "${OLY_TEST_WORK_ROOT}")
foreach(_shard RANGE 0 15)
    set(_work "${OLY_TEST_WORK_ROOT}/shard-${_shard}")
    file(MAKE_DIRECTORY "${_work}")
    add_test(NAME oly.shard.${_shard}
             COMMAND oly_tests --order lex --shard-count ${OLY_TEST_SHARDS}
                               --shard-index ${_shard} "~[integration]" -r compact)
    list(APPEND OLY_TEST_NAMES oly.shard.${_shard})
    set_tests_properties(oly.shard.${_shard} PROPERTIES WORKING_DIRECTORY "${_work}")
endforeach()
# PostgreSQL 集成用例共享一个测试库，必须放在单独进程且不与其他分片交错。
set(_pg_work "${OLY_TEST_WORK_ROOT}/pg")
file(MAKE_DIRECTORY "${_pg_work}")
add_test(NAME oly.pg COMMAND oly_tests --order lex "[integration]" -r compact)
list(APPEND OLY_TEST_NAMES oly.pg)
set_tests_properties(oly.pg PROPERTIES WORKING_DIRECTORY "${_pg_work}" RUN_SERIAL TRUE)
# 测试进程使用各自工作目录，避免快照/临时文件跨分片污染；静态门禁经环境变量定位源码根，
# PostgreSQL 集成夹具经 OLY_PG_SCHEMA_FILE 定位 schema，不再依赖 cwd。
set_tests_properties(${OLY_TEST_NAMES} PROPERTIES
    ENVIRONMENT "OLY_SOURCE_ROOT=${PROJECT_SOURCE_DIR};OLY_PG_SCHEMA_FILE=${PROJECT_SOURCE_DIR}/schema/0001_cell_kernel_v1.sql")

# tool 闸口/缓存（tool 模块就绪时纳入；Boost::json 门控）
if(TARGET Oly::tool)
    target_sources(oly_tests PRIVATE unit/test_tool_gate.cpp unit/test_tool_cache.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::tool)
endif()

# Shared libpq plumbing: pure unit cases plus opt-in OLY_PG_DSN pool/error cases.
if(TARGET Oly::pg)
    target_sources(oly_tests PRIVATE unit/test_pg_pipeline.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::pg)
endif()

# PostgreSQL CellStore 集成测试：模块存在才编译；无 OLY_PG_DSN 时用例显式 SKIP。
if(TARGET Oly::cell_pg)
    target_sources(oly_tests PRIVATE unit/test_cell_pg.cpp unit/test_cell_pg_deadline.cpp
        unit/test_cell_pg_pool.cpp unit/test_cell_provision.cpp unit/test_cell_task_result_journal.cpp
        unit/test_cell_admission_quota_pg.cpp
        unit/test_cell_legacy_drain.cpp
        unit/test_cell_task_fee_pg.cpp
        unit/test_cell_task_admission_pg.cpp unit/test_task_result_confirmation_pg.cpp
        unit/test_task_successor_installation_pg.cpp
        unit/test_task_install_candidates_pg.cpp
        unit/test_world_pg.cpp
        unit/test_scene_pg.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::cell_pg)
    if(WIN32 AND PostgreSQL_ROOT)
        set_tests_properties(${OLY_TEST_NAMES} PROPERTIES
            ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${PostgreSQL_ROOT}/bin")
    endif()
endif()

if(TARGET Oly::memory_pg)
    target_sources(oly_tests PRIVATE unit/test_memory_pg.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::memory_pg)
endif()

if(TARGET Oly::budget_pg)
    target_sources(oly_tests PRIVATE unit/test_budget_pg.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::budget_pg)
endif()

if(TARGET Oly::budget_expiry_worker AND TARGET Oly::budget_pg AND TARGET Oly::cell_svc)
    target_sources(oly_tests PRIVATE unit/test_budget_expiry_worker.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::budget_expiry_worker)
endif()

if(TARGET Oly::entitlement_reconcile_worker AND TARGET Oly::entitlement_pg AND TARGET Oly::budget_pg AND TARGET Oly::cell_svc)
    target_sources(oly_tests PRIVATE unit/test_entitlement_reconcile_worker.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::entitlement_reconcile_worker Oly::entitlement_pg Oly::budget_pg)
endif()

if(TARGET Oly::director_memory_reconcile_worker AND TARGET Oly::director_pg AND TARGET Oly::timeline_pg AND TARGET Oly::memory_pg AND TARGET Oly::cell_svc)
    target_sources(oly_tests PRIVATE unit/test_director_memory_reconcile_worker.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::director_memory_reconcile_worker Oly::director_pg Oly::timeline_pg Oly::memory_pg)

if(TARGET Oly::memory_embedding_worker AND TARGET Oly::memory_pg)
    target_sources(oly_tests PRIVATE unit/test_memory_embedding_worker.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::memory_embedding_worker Oly::memory_pg)
endif()
endif()

if(TARGET Oly::memory_pg)
    target_sources(oly_tests PRIVATE unit/test_memory_context.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::memory_pg)
endif()

if(TARGET Oly::timeline_pg)
    target_sources(oly_tests PRIVATE unit/test_timeline_pg.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::timeline_pg)
endif()

if(TARGET Oly::director_pg)
    target_sources(oly_tests PRIVATE unit/test_director_pg.cpp unit/test_director_autonomy_pg.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::director_pg)
endif()

if(TARGET Oly::autonomy_worker AND TARGET Oly::text_task_executor AND
   TARGET Oly::task_storage_worker AND TARGET Oly::timeline_pg)
    target_sources(oly_tests PRIVATE golden/test_autonomy_worker_pg.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::autonomy_worker Oly::timeline_pg
        Oly::task_storage_worker Oly::text_task_executor)
endif()

if(TARGET Oly::entitlement_pg)
    target_sources(oly_tests PRIVATE unit/test_entitlement_pg.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::entitlement_pg)
endif()

if(TARGET Oly::cell_svc)
    target_sources(oly_tests PRIVATE unit/test_cell_service.cpp unit/test_cell_task_runner.cpp
        unit/test_cell_task_runner_scope.cpp unit/test_task_runner_candidates.cpp
        unit/test_cell_dispatch_acl.cpp unit/test_task_result_codec.cpp
        unit/test_task_handoff_codec.cpp
        unit/test_task_handoff_reconciler.cpp
        unit/test_text_task_envelope.cpp unit/test_text_task_revalidator_pg.cpp
        unit/test_task_result_recovery_pg.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::cell_svc)
endif()

if(TARGET oly-provision)
    find_package(Boost CONFIG REQUIRED COMPONENTS json)
    target_sources(oly_tests PRIVATE unit/test_provision_config.cpp)
    target_link_libraries(oly_tests PRIVATE Boost::json)
endif()

if(TARGET Oly::task_storage_worker)
    target_sources(oly_tests PRIVATE unit/test_task_storage_worker.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::task_storage_worker)
endif()

if(TARGET Oly::task_worker_ops)
    target_sources(oly_tests PRIVATE unit/test_task_worker_ops.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::task_worker_ops)
endif()

if(TARGET Oly::task_handoff_spool)
    target_sources(oly_tests PRIVATE unit/test_task_handoff_spool.cpp
        golden/test_task_handoff_spool_pg.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::task_handoff_spool)
endif()

if(TARGET Oly::task_storage_host)
    target_sources(oly_tests PRIVATE unit/test_task_storage_host.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::task_storage_host)
    add_executable(oly_task_host_failstop support/test_task_storage_host_failstop.cpp)
    target_compile_features(oly_task_host_failstop PRIVATE cxx_std_20)
    target_link_libraries(oly_task_host_failstop PRIVATE Oly::task_storage_host Oly::warnings)
    add_test(NAME oly.task_host_failstop COMMAND oly_task_host_failstop)
    set_tests_properties(oly.task_host_failstop PROPERTIES TIMEOUT 30)
    if(WIN32 AND PostgreSQL_ROOT)
        set_tests_properties(oly.task_host_failstop PROPERTIES
            ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${PostgreSQL_ROOT}/bin")
    endif()
endif()

if(TARGET Oly::text_task_executor)
    target_sources(oly_tests PRIVATE unit/test_text_task_executor.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::text_task_executor)
    if(TARGET Oly::task_storage_worker)
        target_sources(oly_tests PRIVATE golden/test_cell_model_task_pg.cpp)
    endif()
endif()

# Real-PG HTTP/WS e2e uses the exact same gateway library as oly-server.
# Keep both optional dependencies gated; missing OLY_PG_DSN is handled with SKIP.
if(TARGET Oly::api AND TARGET Oly::cell_gateway)
    target_sources(oly_tests PRIVATE
        golden/test_cell_api_pg.cpp
        golden/test_cell_model_task_api.cpp
        golden/test_world_api_pg.cpp
        golden/test_scene_api_pg.cpp
        golden/test_memory_api_pg.cpp
        golden/test_budget_api_pg.cpp
        golden/test_timeline_api_pg.cpp
        unit/test_cell_service_gateway.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::cell_gateway)
    if(TARGET Oly::director_pg)
        target_sources(oly_tests PRIVATE golden/test_director_api_pg.cpp)
        target_link_libraries(oly_tests PRIVATE Oly::director_pg)
    endif()
    if(TARGET Oly::entitlement_pg)
        target_sources(oly_tests PRIVATE golden/test_entitlement_api_pg.cpp)
        target_link_libraries(oly_tests PRIVATE Oly::entitlement_pg)
    endif()
endif()

# api e2e（api 模块就绪时纳入；Boost::json 门控）
if(TARGET Oly::api)
    target_sources(oly_tests PRIVATE golden/test_api_e2e.cpp golden/test_api_config_lifecycle.cpp golden/test_cell_api.cpp unit/test_auth.cpp unit/test_api_guard.cpp unit/test_tool_wiring.cpp unit/test_credential_store.cpp unit/test_external_identity.cpp unit/test_external_login.cpp)
    target_link_libraries(oly_tests PRIVATE Oly::api)
    if(MSVC)
        target_compile_definitions(oly_tests PRIVATE _WIN32_WINNT=0x0601)
    endif()
endif()
