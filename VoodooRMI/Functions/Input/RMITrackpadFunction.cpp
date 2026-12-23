/* SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2021 Avery Black
 * Ported to macOS from linux kernel, original source at
 * https://github.com/torvalds/linux/blob/master/drivers/input/rmi4/rmi_2d_sensor.c
 *
 * Copyright (c) 2011-2016 Synaptics Incorporated
 * Copyright (c) 2011 Unixphere
 */

#include "RMITrackpadFunction.hpp"
#include "RMILogging.h"
#include "RMIMessages.h"
#include <IOKit/IOLib.h>
#include "VoodooInputMultitouch/VoodooInputTransducer.h"

OSDefineMetaClassAndStructors(RMITrackpadFunction, RMIFunction)
#define super RMIFunction

#define RMI_2D_MAX_Z 140
#define RMI_2D_MIN_ZONE_VEL 10
#define RMI_2D_MIN_ZONE_Y_VEL 6
// 打字时间窗过期后，被锁成 INVALID 的触点至少移动这么多原始坐标才允许“解冻”
// （maxX=10200，12 约等于横向 0.12%/帧，抖动达不到，故意滑动一定超过）
#define RMI_2D_UNLOCK_VEL 12
#define RMI_MT2_MAX_PRESSURE 255
#define cfgToPercent(val) ((double) val / 100.0)

static void fillZone (RMI2DSensorZone *zone, int min_x, int min_y, int max_x, int max_y) {
    zone->x_min = min_x;
    zone->y_min = min_y;
    zone->x_max = max_x;
    zone->y_max = max_y;
}

void RMITrackpadFunction::setData(const Rmi2DSensorData &data) {
    this->data = data;
}

const Rmi2DSensorData &RMITrackpadFunction::getData() const {
    return data;
}

bool RMITrackpadFunction::start(IOService *provider)
{
    memset(freeFingerTypes, true, sizeof(freeFingerTypes));
    freeFingerTypes[kMT2FingerTypeUndefined] = false;
 
    for (size_t i = 0; i < MAX_FINGERS; i++) {
        fingerState[i] = RMI_FINGER_LIFTED;
    }
    
    const RmiConfiguration &conf = getConfiguration();
    const int palmRejectWidth = data.maxX * cfgToPercent(conf.palmRejectionWidth);
    const int palmRejectHeight = data.maxY * cfgToPercent(conf.palmRejectionHeight);
    const int trackpointRejectHeight = data.maxY * cfgToPercent(conf.palmRejectionHeightTrackpoint);
    
    /*
     * Calculate reject zones.
     * These zones invalidate any fingers within them when typing
     * or using the trackpoint. 0, 0 is top left
     */
    
    // Top left
    fillZone(&rejectZones[0],
             0, 0,
             palmRejectWidth, palmRejectHeight);
    
    // Top right
    fillZone(&rejectZones[1],
             data.maxX - palmRejectWidth, 0,
             data.maxX, palmRejectHeight);

    // Top band for trackpoint and buttons
    fillZone(&rejectZones[2],
             0, 0,
             data.maxX, trackpointRejectHeight);
    
    // VoodooPS2 keyboard notifs
    setProperty("RM,deliverNotifications", kOSBooleanTrue);
    
    for (int i = 0; i < VOODOO_INPUT_MAX_TRANSDUCERS; i++) {
        auto& transducer = inputEvent.transducers[i];
        transducer.type = FINGER;
        transducer.supportsPressure = true;
        transducer.isValid = 1;
    }
    
    return super::start(provider);
}

IOReturn RMITrackpadFunction::message(UInt32 type, IOService *provider, void *argument)
{
    switch (type)
    {
        case kHandleRMIClickpadSet:
            clickpadState = !!(argument);
            break;
        // VoodooPS2 Messages
        case kKeyboardKeyPressTime:
            lastKeyboardTS = *((uint64_t*) argument);
            invalidateFingers();
            break;
        case kKeyboardGetTouchStatus: {
            bool *result = (bool *) argument;
            *result = trackpadEnable;
            break;
        }
        case kKeyboardSetTouchStatus:
            trackpadEnable = *((bool *) argument);
            break;
    }
    
    return kIOReturnSuccess;
}

bool RMITrackpadFunction::shouldDiscardReport(AbsoluteTime timestamp)
{
    return !trackpadEnable;
}

// Returns zone that finger is in (or 0 if not in a zone)
size_t RMITrackpadFunction::checkInZone(VoodooInputTransducer &obj) {
    TouchCoordinates &fingerCoords = obj.currentCoordinates;
    for (size_t i = 0; i < 3; i++) {
        RMI2DSensorZone &zone = rejectZones[i];
        if (fingerCoords.x >= zone.x_min &&
            fingerCoords.x <= zone.x_max &&
            fingerCoords.y >= zone.y_min &&
            fingerCoords.y <= zone.y_max) {
            return i+1;
        }
    }
    
    return 0;
}

/**
 * RMI2DSensor::handleReport
 * Takes a report from F11/F12 and converts it for VoodooInput
 * This also does some input rejection.
 * There are three zones on the left, right, and top of the trackpad. If a touch starts in those zones, it is not counted until it exits all zones
 * This also does some sanity checks for very wide or very big touch inputs
 * This checks for force touch on Clickpads only, where the trackpad is able to be pressed down.
 */
void RMITrackpadFunction::handleReport(RMI2DSensorReport *report)
{
    const RmiConfiguration &conf = getConfiguration();
    
    bool discardRegions = (report->timestamp - lastKeyboardTS) < (conf.disableWhileTypingTimeout * MILLI_TO_NANO);
    
    size_t maxIdx = report->fingers > MAX_FINGERS ? MAX_FINGERS : report->fingers;
    reportSeq++;
    for (int i = 0; i < maxIdx; i++) {
        rmi_2d_sensor_abs_object obj = report->objs[i];
        
        bool isValidObj = obj.type == RMI_2D_OBJECT_FINGER ||
                          obj.type == RMI_2D_OBJECT_STYLUS ||
                          // Allow inaccurate objects as they are likely invalid, which we want to track still
                          // This can be a random finger or one which was lifted up slightly
                          obj.type == RMI_2D_OBJECT_INACCURATE;
        
        auto& transducer = inputEvent.transducers[i];
        transducer.isTransducerActive = isValidObj;
        transducer.secondaryId = i;
        
        // Finger lifted, make finger valid
        if (!isValidObj) {
            fingerState[i] = RMI_FINGER_LIFTED;
            typingInvalid[i] = false;
            forceTouchFrames[i] = 0;
            forceTouchConfirmCount[i] = 0;
            // 抬指必须把压力归零。FORCE_TOUCH 期间 pressure 是满值，残留在
            // 这里会让下次同一索引用手指的首帧带着满压发出去，系统当即误判
            // 为一次 Force Click —— 就是日志里那些只有 1 帧的 stage 2 幻影。
            transducer.currentCoordinates.pressure = 0;
            continue;
        }
        
        // 先算本帧相对上一帧的移动量，再更新 previousCoordinates。
        // 解冻判定必须用它，否则 previous 已被覆盖成 current，dx/dy 恒为 0。
        int frameDx = abs((int) transducer.currentCoordinates.x - (int) obj.x);
        int frameDy = abs((int) transducer.currentCoordinates.y - (int) (data.maxY - obj.y));

        transducer.isTransducerActive = true;
        transducer.previousCoordinates = transducer.currentCoordinates;
        transducer.currentCoordinates.width = obj.z * cfgToPercent(conf.widthScale);
        transducer.timestamp = report->timestamp;
        
        transducer.currentCoordinates.x = obj.x;
        transducer.currentCoordinates.y = data.maxY - obj.y;
        
        // 打字中：把所有触摸一律降级为手掌（INVALID）。
        // discardRegions 原先只用于禁止多指手势，普通触摸仍照常参与光标移动与点击，
        // 所以键盘输入时掌根或拇指边缘碰到板面，光标就会乱跳、顺手拖选一段文本，
        // 后续按键再覆盖掉选中内容，看起来就像「把刚输入的字全删了」。
        // 判成 INVALID 后不再作为有效触点上报（isTransducerActive=false），系统看到的是触点结束。
        // 同时记下 typingInvalid：仅因打字时间窗被锁住的“本来合法的手指”，窗口过期后
        // 允许凭明确的移动解冻（见 case RMI_FINGER_INVALID），静止的掌根依旧保持 INVALID。
        if (discardRegions) {
            typingInvalid[i] = !(obj.z > conf.maxZ ||
                                 (conf.palmRejectionMaxObjWidth != 0xFF && obj.wx > conf.palmRejectionMaxObjWidth) ||
                                 (conf.palmRejectionMaxObjHeight != 0xFF && obj.wy > conf.palmRejectionMaxObjHeight) ||
                                 obj.type == RMI_2D_OBJECT_INACCURATE);
            fingerState[i] = RMI_FINGER_INVALID;
            forceTouchFrames[i] = 0;
            forceTouchConfirmCount[i] = 0;
        }
        
        switch (fingerState[i]) {
            case RMI_FINGER_LIFTED:
                fingerState[i] = RMI_FINGER_STARTED_IN_ZONE;
                // Current position is starting position, make sure velocity is zero
                transducer.previousCoordinates = transducer.currentCoordinates;
                
                /* fall through */
            case RMI_FINGER_STARTED_IN_ZONE: {
                size_t zone = checkInZone(transducer);
                if (zone == 0) {
                    fingerState[i] = RMI_FINGER_VALID;
                }
                
                int velocityX = abs((int) transducer.currentCoordinates.x - (int) transducer.previousCoordinates.x);
                int velocityY = abs((int) transducer.currentCoordinates.y - (int) transducer.previousCoordinates.y);

                IOLogDebug("Velocity: %d %d Zone: %ld", velocityX, velocityY, zone);
                if (velocityX > RMI_2D_MIN_ZONE_VEL ||
                    (zone == 3 && velocityY > RMI_2D_MIN_ZONE_Y_VEL)) {
                    fingerState[i] = RMI_FINGER_VALID;
                }
            }
                /* fall through */
            case RMI_FINGER_VALID:
                // 0xFF 是这两个阈值的历史默认值，含义是「不启用」。
                // wx/wy 本身是 UInt8，直接拿 > 0xFF 比较永远不成立，
                // 所以这两项手掌判定此前是死代码，只有 maxZ 和 INACCURATE 在起作用。
                if (obj.z > conf.maxZ ||
                    (conf.palmRejectionMaxObjWidth != 0xFF && obj.wx > conf.palmRejectionMaxObjWidth) ||
                    (conf.palmRejectionMaxObjHeight != 0xFF && obj.wy > conf.palmRejectionMaxObjHeight) ||
                    obj.type == RMI_2D_OBJECT_INACCURATE) {
                    
                    fingerState[i] = RMI_FINGER_INVALID;
                    typingInvalid[i] = false; // 手掌/超宽：锁到抬指，不走打字解冻
                }
                
                // Force touch emulation only works with clickpads (button underneath trackpad)
                // Lock finger in place and in force touch until lifted
                // Checks for VALID input before registering as force touch
                // 拖动中（物理键已按下）不介入压力：否则满压脉冲与按键事件打架，
                // 表现为拖动发黏、松手后指针不释放。
                if (conf.forceTouchRequireNoButton && clickpadState) {
                    forceTouchConfirmCount[i] = 0;
                } else if (confirmForceTouch(i, obj.z) && fingerState[i] == RMI_FINGER_VALID) {
                    fingerState[i] = RMI_FINGER_FORCE_TOUCH;
                    forceTouchFrames[i] = 0;
                    forceTouchConfirmCount[i] = 0;
                }
                
                break;
            case RMI_FINGER_FORCE_TOUCH:
                // 退出改用独立的释放阈值：避免 z 在进入阈值附近抖动时反复进出 Force Touch
                if (!isForceTouchRelease(obj.z)) {
                    fingerState[i] = RMI_FINGER_VALID;
                    forceTouchFrames[i] = 0;
                    forceTouchConfirmCount[i] = 0;
                    transducer.currentCoordinates.pressure = 0;
                    break;
                }

                // 边沿触发：只在越过阈值后输出有限帧的满压脉冲。
                // 持续给 255 会被 macOS 当成「一直按住」，导致窗口拖动粘住、松手后仍不释放指针。
                if (forceTouchFrames[i] < conf.forceTouchHoldFrames) {
                    // 上游行为是把坐标钉在上一帧；设为 false 后压力态下光标仍可正常移动
                    if (conf.forceTouchFreezeCoordinates)
                        transducer.currentCoordinates = transducer.previousCoordinates;
                    transducer.currentCoordinates.pressure = RMI_MT2_MAX_PRESSURE;
                    forceTouchFrames[i]++;
                } else {
                    transducer.currentCoordinates.pressure = 0;
                }
                break;
            case RMI_FINGER_INVALID:
                // 被判定为手掌或超宽触摸时不该带任何压力，否则残值会一路发到系统
                transducer.currentCoordinates.pressure = 0;
                // 仅因打字时间窗被锁住的触点：窗口过期后若出现明确移动，解冻并重新走
                // 正常的区域/有效性判定；静止不动的（掌根搭在板上）继续 INVALID 直到抬指。
                // 没有这一步时，打完字紧接着用触控板，同一批触点会一直“死”到抬手，
                // 体感就是触控板莫名很迟钝、要抬起来重放才行。
                if (typingInvalid[i] && !discardRegions && obj.z <= conf.maxZ) {
                    if (frameDx >= RMI_2D_UNLOCK_VEL || frameDy >= RMI_2D_UNLOCK_VEL) {
                        typingInvalid[i] = false;
                        forceTouchFrames[i] = 0;
                        forceTouchConfirmCount[i] = 0;
                        transducer.previousCoordinates = transducer.currentCoordinates;
                        // 解锁后清掉之前的 Palm 标记，让第二循环重新分配正常手指类型
                        if (transducer.fingerType != kMT2FingerTypeUndefined)
                            freeFingerTypes[transducer.fingerType] = true;
                        transducer.fingerType = kMT2FingerTypeUndefined;
                        freeFingerTypes[kMT2FingerTypePalm] = true;
                        fingerState[i] = checkInZone(transducer) ? RMI_FINGER_STARTED_IN_ZONE : RMI_FINGER_VALID;
                    }
                }
                break;
        }
        
        // 只有真正会交给系统的手指才算“有效”。INVALID（手掌、超宽、打字窗内）与
        // STARTED_IN_ZONE（拒绝带待定）都不能算，否则下游多指判定会被它们骗到。
        transducer.isTransducerActive = fingerState[i] == RMI_FINGER_VALID ||
                                        fingerState[i] == RMI_FINGER_FORCE_TOUCH;
        
        IOLogDebug("Finger num: %d (%s) (%d, %d) [Z: %u WX: %u WY: %u FingerType: %d Pressure: %d]",
                   i,
                   fingerState[i] != RMI_FINGER_INVALID ? "valid" : "invalid",
                   obj.x, obj.y, obj.z, obj.wx, obj.wy,
                   transducer.fingerType,
                   transducer.currentCoordinates.pressure
                   );
    }
    
    // 只统计状态机跑完后真正有效的手指（VALID / FORCE_TOUCH）。
    // 原先是见到 FINGER 类型就计数，把刚被判成 INVALID 的触点（手掌、z 超限、
    // 打字窗内降级）和拒绝带里的待定触点也算了进去：两指滚动 + 一个被丢弃的掌缘
    // 就会凑成 3，isGesture 成立并把拒绝带触点激活成“第三指” → 两指滚动被识别成三指手势。
    int activeFingerCount = 0;
    for (size_t i = 0; i < maxIdx; i++) {
        if (fingerState[i] == RMI_FINGER_VALID || fingerState[i] == RMI_FINGER_FORCE_TOUCH)
            activeFingerCount++;
    }
    
    if (activeFingerCount >= 4 && freeFingerTypes[kMT2FingerTypeThumb]) {
        setThumbFingerType(maxIdx, report);
    }
    
    bool isGesture = !discardRegions && activeFingerCount > 2;
    
    // Second loop to get finger type and allow gestures
    for (size_t i = 0; i < maxIdx; i++) {
        auto& trans = inputEvent.transducers[i];
        
        if (isGesture &&
            fingerState[i] == RMI_FINGER_STARTED_IN_ZONE) {
            trans.isTransducerActive = true;
        }
        
        if (trans.isTransducerActive) {
            if (trans.fingerType == kMT2FingerTypeUndefined ||
                trans.fingerType == kMT2FingerTypePalm) {
                trans.fingerType = getFingerType();
            }
        } else if (fingerState[i] == RMI_FINGER_INVALID) {
            // 被丢弃的触点必须明确标成 Palm：否则 VoodooInput 会把 State=Stop
            // 但类型未定义的触点原样发给 macOS，多指手势状态机会把它算成一根手指
            // （两指滚动 + 一个掌缘 INVALID = 三指手势）。
            if (trans.fingerType != kMT2FingerTypeUndefined &&
                trans.fingerType != kMT2FingerTypePalm) {
                freeFingerTypes[trans.fingerType] = true;
            }
            trans.fingerType = kMT2FingerTypePalm;
            freeFingerTypes[kMT2FingerTypePalm] = false;
        } else {
            // Free finger
            if (trans.fingerType != kMT2FingerTypeUndefined)
                freeFingerTypes[trans.fingerType] = true;
            trans.fingerType = kMT2FingerTypeUndefined;
        }
    }
    
    // z 诊断：按 DebugZInterval（毫秒）节流，打印每个触点的真实 z / wx / wy 与状态机位置。
    // 用于确定这块板的 z 量程：轻触基线在哪、用力压到多少、按物理键时飙到多少。
    if (conf.debugZInterval > 0) {
        uint64_t interval = (uint64_t) conf.debugZInterval * MILLI_TO_NANO;
        if (lastZLogTS == 0 || (uint64_t)(report->timestamp - lastZLogTS) > interval) {
            lastZLogTS = report->timestamp;
            IOLog("RMITP n=%d btn=%d", (int) maxIdx, clickpadState ? 1 : 0);
            for (size_t i = 0; i < maxIdx; i++) {
                IOLog("RMITP   [%d] type=%d z=%u wx=%u wy=%u state=%d press=%d",
                      (int) i, (int) report->objs[i].type, report->objs[i].z,
                      report->objs[i].wx, report->objs[i].wy,
                      (int) fingerState[i],
                      inputEvent.transducers[i].currentCoordinates.pressure);
            }

            // IOLog 在新版 macOS 上常被日志系统丢弃，这里同时把第一根手指的关键量
            // 暴露成 IORegistry 属性，用 `ioreg -c RMIBus -r -d1 | grep DBG_` 即可实时读取。
            IOService *host = getProvider();
            if (host != nullptr) {
                auto &o0 = report->objs[0];
                host->setProperty("DBG_N", (unsigned long long) maxIdx, 8);
                host->setProperty("DBG_X", (unsigned long long) o0.x, 8);
                host->setProperty("DBG_Y", (unsigned long long) o0.y, 8);
                host->setProperty("DBG_Z", (unsigned long long) o0.z, 8);
                host->setProperty("DBG_WX", (unsigned long long) o0.wx, 8);
                host->setProperty("DBG_WY", (unsigned long long) o0.wy, 8);
                host->setProperty("DBG_ST", (unsigned long long) fingerState[0], 8);
                host->setProperty("DBG_PR", (unsigned long long) inputEvent.transducers[0].currentCoordinates.pressure, 8);
                host->setProperty("DBG_BTN", (unsigned long long) (clickpadState ? 1 : 0), 8);
                host->setProperty("DBG_CF", (unsigned long long) forceTouchConfirmCount[0], 8);
                // 打字屏蔽状态：1 表示当前帧处于「刚有按键按下」的时间窗内，触摸会被降级为手掌
                host->setProperty("DBG_TYPING", (unsigned long long) (discardRegions ? 1 : 0), 8);
            }
        }
    }

    // F30 的按键释放依赖 I2C 读成功（读取失败时 reportButton 直接 return），
    // 一次读失败就会丢掉「已松手」这条通知，clickpadState 随即永久卡在 true，
    // 表现为松开手指后指针仍粘着不放、要把物理键再按一遍才能恢复。
    // 手指全部离开时按键状态已不可信，这里直接复位；发送时再要求确有手指，
    // 双保险确保「没有手指就绝不会报出按键按下」。
    if (activeFingerCount == 0)
        clickpadState = false;

    inputEvent.transducers[0].isPhysicalButtonDown = clickpadState && activeFingerCount > 0;
    inputEvent.contact_count = maxIdx;
    inputEvent.timestamp = report->timestamp;
    
    sendVoodooInputPacket(kIOMessageVoodooInputMessage, &inputEvent);
    for (int i = 0; i < VOODOO_INPUT_MAX_TRANSDUCERS; i++) {
        inputEvent.transducers[i].isTransducerActive = false;
    }
}

// Take the most obvious lowest fingers - otherwise take finger with greatest area
void RMITrackpadFunction::setThumbFingerType(size_t maxIdx, RMI2DSensorReport *report)
{
    size_t lowestFingerIndex = -1;
    size_t greatestFingerIndex = -1;
    UInt32 minY = 0, secondLowest = 0;
    UInt32 maxDiff = 0;
    UInt32 maxArea = 0;
    
    const RmiConfiguration &conf = getConfiguration();
    
    for (size_t i = 0; i < maxIdx; i++) {
        auto &trans = inputEvent.transducers[i];
        rmi_2d_sensor_abs_object *obj = &report->objs[i];
        
        if (!trans.isTransducerActive)
            continue;
        
        if (trans.currentCoordinates.y > minY) {
            lowestFingerIndex = i;
            secondLowest = minY;
            minY = trans.currentCoordinates.y;
        }
        
        if (trans.currentCoordinates.y > secondLowest && trans.currentCoordinates.y < minY) {
            secondLowest = trans.currentCoordinates.y;
        }
        
        if (obj->z > maxArea) {
            maxDiff = (obj->wy - obj->wx);
            maxArea = obj->z;
            greatestFingerIndex = i;
        }
    }
    
    if (minY - secondLowest < conf.minYDiffGesture || greatestFingerIndex == -1) {
        lowestFingerIndex = greatestFingerIndex;
    }
    
    if (lowestFingerIndex == -1) {
        IOLogError("LowestFingerIndex = -1 When there are 4+ fingers");
        return;
    }
    
    auto &trans = inputEvent.transducers[lowestFingerIndex];
    if (trans.fingerType != kMT2FingerTypeUndefined)
        freeFingerTypes[trans.fingerType] = true;
    
    trans.fingerType = kMT2FingerTypeThumb;
    freeFingerTypes[kMT2FingerTypeThumb] = false;
}

// Assign the first free finger (other than the thumb)
MT2FingerType RMITrackpadFunction::getFingerType()
{
    for (MT2FingerType i = kMT2FingerTypeIndexFinger; i < kMT2FingerTypeCount; i = (MT2FingerType)(i + 1)) {
        if (freeFingerTypes[i]) {
            freeFingerTypes[i] = false;
            return i;
        }
    }
    
    return kMT2FingerTypeUndefined;
}

/**
 * RMI2DSensor::invalidateFingers
 * Invalidate fingers which are in zones currently
 * Used when keyboard or trackpoint send events
 */
void RMITrackpadFunction::invalidateFingers() {
    for (size_t i = 0; i < MAX_FINGERS; i++) {
        VoodooInputTransducer &finger = inputEvent.transducers[i];
        
        if (fingerState[i] == RMI_FINGER_LIFTED ||
            fingerState[i] == RMI_FINGER_INVALID)
            continue;
        
        if (checkInZone(finger) > 0) {
            fingerState[i] = RMI_FINGER_INVALID;
            typingInvalid[i] = true;
        }
    }
}

bool RMITrackpadFunction::isForceTouch(UInt8 pressure) {
    const RmiConfiguration &conf = getConfiguration();
    switch (conf.forceTouchType) {
        case RMI_FT_DISABLE:
            return false;
        case RMI_FT_CLICK_AND_SIZE:
            return clickpadState && pressure > conf.forceTouchMinPressure;
        case RMI_FT_SIZE:
            return pressure > conf.forceTouchMinPressure;
    }
    return false;
}

// 连续帧确认：z 连续 N 帧超过进入阈值才返回 true。
// ForceTouchConfirmFrames <= 1 时退化为上游的单帧判定，行为完全不变。
// 计数在某帧不达标、抬指、或跨度超过 ForceTouchConfirmWindow 时清零重计。
bool RMITrackpadFunction::confirmForceTouch(size_t i, UInt8 z) {
    const RmiConfiguration &conf = getConfiguration();
    if (conf.forceTouchConfirmFrames <= 1) {
        return isForceTouch(z);
    }

    if (!isForceTouch(z)) {
        forceTouchConfirmCount[i] = 0;
        return false;
    }

    bool expired = conf.forceTouchConfirmWindow > 0 &&
                   forceTouchConfirmCount[i] > 0 &&
                   (reportSeq - forceTouchConfirmFirstSeq[i]) > conf.forceTouchConfirmWindow;
    if (forceTouchConfirmCount[i] == 0 || expired) {
        forceTouchConfirmFirstSeq[i] = reportSeq;
        forceTouchConfirmCount[i] = 1;
        return false;
    }

    if (forceTouchConfirmCount[i] < conf.forceTouchConfirmFrames) {
        forceTouchConfirmCount[i]++;
    }
    return forceTouchConfirmCount[i] >= conf.forceTouchConfirmFrames;
}

// FORCE_TOUCH 的退出判定：优先用独立的释放阈值构成迟滞区间。
// ForceTouchReleasePressure 为 0 时退回与进入阈值相同（即上游行为，无迟滞）。
bool RMITrackpadFunction::isForceTouchRelease(UInt8 pressure) {
    const RmiConfiguration &conf = getConfiguration();
    uint32_t releaseThreshold = conf.forceTouchReleasePressure > 0 ?
                                conf.forceTouchReleasePressure : conf.forceTouchMinPressure;
    switch (conf.forceTouchType) {
        case RMI_FT_DISABLE:
            return false;
        case RMI_FT_CLICK_AND_SIZE:
            return clickpadState && pressure > releaseThreshold;
        case RMI_FT_SIZE:
            return pressure > releaseThreshold;
    }
    return false;
}
