if (NOT DEFINED LAUNCHER OR NOT DEFINED DIAGNOSTIC_DLL OR
    NOT DEFINED PROBE OR NOT DEFINED LOG_ROOT)
    message(FATAL_ERROR "诊断测试缺少启动器、DLL、实验程序或日志目录参数")
endif ()

string(TIMESTAMP run_timestamp "%Y%m%d-%H%M%S")
string(RANDOM LENGTH 8 ALPHABET 0123456789abcdef run_suffix)
set(log_directory "${LOG_ROOT}/nt-pending-${run_timestamp}-${run_suffix}")
file(MAKE_DIRECTORY "${log_directory}")

execute_process(
    COMMAND
        "${CMAKE_COMMAND}" -E env
        "YUMEDISK_WINAPI_DIAGNOSTIC_DLL=${DIAGNOSTIC_DLL}"
        "${LAUNCHER}" "${PROBE}" "${log_directory}"
    RESULT_VARIABLE probe_result
    OUTPUT_VARIABLE probe_output
    ERROR_VARIABLE probe_error
)

if (NOT probe_result EQUAL 0)
    message(FATAL_ERROR
        "注入后的 NT pending 实验失败：${probe_result}\n${probe_output}\n${probe_error}")
endif ()

if (NOT probe_output MATCHES "event=nt_submit status=0x00000103" OR
    NOT probe_output MATCHES "event=synthetic_pending_mapping ntstatus=0x00000103 win32=997" OR
    NOT probe_output MATCHES "event=probe_end result=ok")
    message(FATAL_ERROR "NT pending 实验输出不完整：\n${probe_output}")
endif ()

file(GLOB diagnostic_logs "${log_directory}/yumedisk-winapi-*.log")
list(LENGTH diagnostic_logs log_count)
if (NOT log_count EQUAL 1)
    message(FATAL_ERROR "预期恰好生成一份诊断日志，实际为 ${log_count}")
endif ()

list(GET diagnostic_logs 0 diagnostic_log)
file(READ "${diagnostic_log}" log_content)
foreach (required_marker
        "event=diagnostic_start"
        "api=WaitForSingleObject"
        "nt_completion_for=NtReadFile"
        "api=RtlNtStatusToDosError"
        "raw_error=997"
        "event=diagnostic_stop")
    string(FIND "${log_content}" "${required_marker}" marker_position)
    if (marker_position EQUAL -1)
        message(FATAL_ERROR "诊断日志缺少字段：${required_marker}\n${log_content}")
    endif ()
endforeach ()
