#pragma once

namespace tvbox {

constexpr const char* kVersion = "1.0.0";
constexpr int kApiVersion = 1;

// 供 C 接口使用的返回码
enum class ErrorCode : int {
    Ok = 0,
    InvalidArgument = 1,
    NotLoaded = 2,
    LoadFailed = 3,
    InvokeFailed = 4,
    InternalError = 5,
};

// Spider 契约方法名（C 接口暴露用）
constexpr const char* kSupportedSpiderMethods =
    "init,homeContent,homeVideoContent,categoryContent,detailContent,"
    "searchContent,playerContent,isVideoFormat,manualVideoCheck,destroy";

} // namespace tvbox
