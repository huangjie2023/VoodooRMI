/*
 * Configuration.hpp
 * SMBus Controller Driver for macOS X
 *
 * Copyright (c) 2019 Leonard Kleinhans <leo-labs>
 *
 */

#ifndef Configuration_hpp
#define Configuration_hpp 

#include <IOKit/IOLib.h>
#include <libkern/c++/OSArray.h>

#define DEFAULT_MULT 10

#define setPropertyBoolean(dict, name, boolean) \
    do { dict->setObject(name, boolean ? kOSBooleanTrue : kOSBooleanFalse); } while (0)

// define a OSNumber(OSObject) *value before use
#define setPropertyNumber(dict, name, number, bits) \
    do { \
        value = OSNumber::withNumber(number, bits); \
        if (value != nullptr) { \
            dict->setObject(name, value); \
            value->release(); \
        } \
    } while (0)

#define setPropertyString(dict, name, str) \
    do { \
        value = OSString::withCString(str); \
        if (value != nullptr) { \
            dict->setObject(name, value); \
            value->release(); \
        } \
    } while (0)

// Force touch types
enum RmiForceTouchMode {
    RMI_FT_DISABLE = 0,
    RMI_FT_CLICK_AND_SIZE = 1,
    RMI_FT_SIZE = 2,
};

struct RmiConfiguration {
    /* F03 */
    uint32_t trackpointMult {DEFAULT_MULT};
    uint32_t trackpointScrollXMult {DEFAULT_MULT};
    uint32_t trackpointScrollYMult {DEFAULT_MULT};
    uint32_t trackpointDeadzone {1};
    /* RMI2DSensor */
    uint32_t forceTouchMinPressure {78};
    // Force Touch 释放阈值（迟滞）：z 低于此值才退出 FORCE_TOUCH。
    // 0 表示与 forceTouchMinPressure 相同，即上游原有的无迟滞行为。
    uint32_t forceTouchReleasePressure {72};
    // 进入 FORCE_TOUCH 后是否把坐标钉在上一帧（上游行为为 true）。
    // 设为 false 时压力态下光标仍可移动，更接近真 Mac 的 Force Touch。
    bool forceTouchFreezeCoordinates {true};
    // Force Touch 满压脉冲持续帧数（边沿触发）。
    // 持续输出 255 会让 macOS 认为「一直按着」，造成窗口拖动粘住、指针不释放。
    // 只在越过阈值的前几帧给 255，之后归 0，系统按「一次点击」处理。
    uint32_t forceTouchHoldFrames {300};
    // 连续帧确认：z 必须连续 N 帧超过进入阈值才允许进入 FORCE_TOUCH。
    // 0/1 表示关闭（沿用上游「单帧即触发」）。用于滤掉起手/抬手瞬间的 z 尖峰。
    uint32_t forceTouchConfirmFrames {3};
    // 确认窗口跨度（帧数）：超过则清零重计，防止慢速滑动中零星抖动凑够连续帧。
    uint32_t forceTouchConfirmWindow {12};
    // 物理键已按下时是否禁止「新进入」压力态。
    // 拖窗口/拖选文字时 clickpadState 恒为 true，而拖动本身会让 z 升到 76~83，
    // 若此时进入 FORCE_TOUCH 并输出满压，会和按键事件打架：表现为拖动中指针黏住、
    // 松手后仍不释放。true 表示拖动过程中不介入压力，只在「未按键的纯按压」时触发。
    // 注意：只拦「进入」，不影响已进入压力态后按键按下（那正是 Force Click 的用法）。
    bool forceTouchRequireNoButton {true};
    // z 诊断日志的节流间隔（毫秒），0 表示关闭。
    // 开启后用 `log stream --predicate 'eventMessage CONTAINS "RMITP"'` 抓取真实 z 分布。
    uint32_t debugZInterval {0};
    uint32_t minYDiffGesture {200};
    // z 上限：超过即判为手掌丢弃（原为编译期常量 140，此处改为可配置）
    uint32_t maxZ {140};
    // 压力/接触宽度缩放百分比：width = z * widthScale / 100（默认 50 即原 z/2.0）
    uint32_t widthScale {50};
    // Time units are in milliseconds
    uint64_t disableWhileTypingTimeout {2000};
    uint64_t disableWhileTrackpointTimeout {2000};
    // Palm Rejection
    uint8_t palmRejectionMaxObjWidth {0xFF};
    uint8_t palmRejectionMaxObjHeight {0xFF};
    // Percentage out of 100
    uint8_t palmRejectionWidth {15};
    uint8_t palmRejectionHeight {80};
    uint8_t palmRejectionHeightTrackpoint {20};
    RmiForceTouchMode forceTouchType {RMI_FT_SIZE};
};

// Data for F30 and F3A
struct RmiGpioData {
    bool clickpad {false};
    bool trackpointButtons {true};
};


class Configuration {
public:
    static bool loadBoolConfiguration(OSDictionary *dict, const char* configurationKey, bool *defaultValue);
    static bool loadUInt8Configuration(OSDictionary *dict, const char* configurationKey, UInt8 *defaultValue);
    static bool loadUInt32Configuration(OSDictionary *dict, const char *configurationKey, UInt32 *defaultValue);
    static bool loadUInt64Configuration(OSDictionary *dict, const char* configurationKey, UInt64 *defaultValue);
    static OSDictionary *mapArrayToDict(OSArray *arr);
    
private:
    Configuration() {}
};

#endif /* Configuration_hpp */
