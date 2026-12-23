#if defined(__APPLE__)

#import <Foundation/Foundation.h>
#import <IOKit/usb/USB.h>
#import <IOUSBHost/IOUSBHost.h>

#include "MacIOUSBHostBot.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace carta {
namespace {

std::string sanitizeSingleLine(std::string s) {
    for (char& ch : s) {
        if (ch == '\r' || ch == '\n') {
            ch = ' ';
        }
    }
    return s;
}

std::string formatNsError(NSError* err) {
    if (err == nil) {
        return "unknown error";
    }
    std::ostringstream oss;
    const char* domain = err.domain ? err.domain.UTF8String : "unknown";
    const auto code = static_cast<unsigned int>(static_cast<IOReturn>(err.code));
    oss << domain << " 0x" << std::hex << code << std::dec;
    NSString* desc = err.localizedDescription;
    std::string descStr;
    if (desc != nil && desc.length > 0 && desc.UTF8String != nullptr) {
        descStr = sanitizeSingleLine(desc.UTF8String);
        oss << ": " << descStr;
    }
    NSString* reason = err.localizedFailureReason;
    if (reason != nil && reason.length > 0 && reason.UTF8String != nullptr) {
        const std::string reasonStr = sanitizeSingleLine(reason.UTF8String);
        if (!reasonStr.empty() && reasonStr != descStr) {
            oss << " (reason: " << reasonStr << ")";
        }
    }
    id underlyingObj = err.userInfo ? err.userInfo[NSUnderlyingErrorKey] : nil;
    if ([underlyingObj isKindOfClass:[NSError class]]) {
        NSError* uErr = static_cast<NSError*>(underlyingObj);
        const char* uDomain = uErr.domain ? uErr.domain.UTF8String : "unknown";
        const auto uCode = static_cast<unsigned int>(static_cast<IOReturn>(uErr.code));
        oss << " [underlying " << uDomain << " 0x" << std::hex << uCode << std::dec;
        NSString* uDesc = uErr.localizedDescription;
        if (uDesc != nil && uDesc.length > 0 && uDesc.UTF8String != nullptr) {
            oss << ": " << sanitizeSingleLine(uDesc.UTF8String);
        }
        oss << "]";
    }
    return oss.str();
}

bool isStallCode(IOReturn code) noexcept {
    return code == kUSBHostReturnPipeStalled || code == kIOUSBPipeStalled;
}

bool isTimeoutCode(IOReturn code) noexcept {
    return code == kIOReturnTimeout || code == kIOUSBTransactionTimeout;
}

bool readChildU32(io_registry_entry_t entry, CFStringRef key, std::uint32_t& out) noexcept {
    CFTypeRef val = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!val) {
        return false;
    }
    bool ok = false;
    if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        std::int64_t tmp = 0;
        if (CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberSInt64Type, &tmp)) {
            out = static_cast<std::uint32_t>(tmp);
            ok = true;
        }
    }
    CFRelease(val);
    return ok;
}

std::string describeHostDeviceChildren(io_service_t devSvc) {
    if (devSvc == IO_OBJECT_NULL) {
        return "none";
    }
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(devSvc, kIOServicePlane, &iter) != KERN_SUCCESS ||
        iter == IO_OBJECT_NULL) {
        return "none";
    }
    std::ostringstream oss;
    int count = 0;
    io_registry_entry_t child = IO_OBJECT_NULL;
    while ((child = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        if (count < 12) {
            if (count > 0) {
                oss << ", ";
            }
            io_name_t clsName{};
            if (IOObjectGetClass(child, clsName) == KERN_SUCCESS) {
                oss << clsName;
            } else {
                oss << "?";
            }
            std::uint32_t ifNum = 0;
            if (readChildU32(child, CFSTR("bInterfaceNumber"), ifNum)) {
                oss << "(if=" << ifNum << ")";
            }
        }
        ++count;
        IOObjectRelease(child);
    }
    IOObjectRelease(iter);
    if (count == 0) {
        return "none";
    }
    if (count > 12) {
        oss << ", +" << (count - 12) << " more";
    }
    return oss.str();
}

class MacIOUSBHostBotPipe final : public IUsbBotPipe {
  public:
    MacIOUSBHostBotPipe(IOUSBHostDevice* dev, IOUSBHostInterface* iface, IOUSBHostPipe* inPipe,
                        IOUSBHostPipe* outPipe, std::uint8_t ifaceNum) noexcept
        : dev_(dev), iface_(iface), inPipe_(inPipe), outPipe_(outPipe), ifaceNum_(ifaceNum) {}

    ~MacIOUSBHostBotPipe() override {
        @autoreleasepool {
            ioBufCache_.clear();
            inPipe_ = nil;
            outPipe_ = nil;
            if (iface_ != nil) {
                [iface_ destroy];
                iface_ = nil;
            }
            if (dev_ != nil) {
                [dev_ destroy];
                dev_ = nil;
            }
        }
    }

    UsbPipeStatus bulkOut(const std::uint8_t* data, int len, int& actualOut, int timeoutMs,
                          std::string& error) override {
        @autoreleasepool {
            actualOut = 0;
            if (outPipe_ == nil) {
                error = "IOUSBHost bulk OUT pipe is closed.";
                return UsbPipeStatus::IoError;
            }
            if (len < 0) {
                error = "IOUSBHost bulk OUT received negative length.";
                return UsbPipeStatus::IoError;
            }
            if (len > 0 && data == nullptr) {
                error = "IOUSBHost bulk OUT received null data pointer.";
                return UsbPipeStatus::IoError;
            }

            NSMutableData* buf = nil;
            if (len > 0) {
                buf = acquireIoBuffer(static_cast<std::size_t>(len), error);
                if (buf == nil) {
                    return UsbPipeStatus::IoError;
                }
                std::memcpy(buf.mutableBytes, data, static_cast<std::size_t>(len));
            }

            const NSTimeInterval timeoutSec =
                timeoutMs > 0 ? (static_cast<double>(timeoutMs) / 1000.0) : 0.0;
            NSUInteger xfer = 0;
            NSError* nsErr = nil;
            const BOOL ok = [outPipe_ sendIORequestWithData:buf
                                           bytesTransferred:&xfer
                                          completionTimeout:timeoutSec
                                                      error:&nsErr];
            actualOut = static_cast<int>(xfer);
            if (ok) {
                return UsbPipeStatus::Ok;
            }

            const IOReturn code = nsErr != nil ? static_cast<IOReturn>(nsErr.code) : kIOReturnError;
            if (isStallCode(code)) {
                error = "IOUSBHost bulk OUT stalled (PIPE)";
                return UsbPipeStatus::Stall;
            }
            if (isTimeoutCode(code)) {
                error = "IOUSBHost bulk OUT timed out";
                return UsbPipeStatus::Timeout;
            }
            error = "IOUSBHost bulk OUT failed (len=" + std::to_string(len) +
                    ", xfer=" + std::to_string(static_cast<unsigned long long>(xfer)) +
                    "): " + formatNsError(nsErr);
            return UsbPipeStatus::IoError;
        }
    }

    UsbPipeStatus bulkIn(std::uint8_t* data, int maxLen, int& actualOut, int timeoutMs,
                         std::string& error) override {
        @autoreleasepool {
            actualOut = 0;
            if (inPipe_ == nil) {
                error = "IOUSBHost bulk IN pipe is closed.";
                return UsbPipeStatus::IoError;
            }
            if (maxLen < 0) {
                error = "IOUSBHost bulk IN received negative length.";
                return UsbPipeStatus::IoError;
            }

            NSMutableData* buf = nil;
            if (maxLen > 0) {
                buf = acquireIoBuffer(static_cast<std::size_t>(maxLen), error);
                if (buf == nil) {
                    return UsbPipeStatus::IoError;
                }
            }

            const NSTimeInterval timeoutSec =
                timeoutMs > 0 ? (static_cast<double>(timeoutMs) / 1000.0) : 0.0;
            NSUInteger xfer = 0;
            NSError* nsErr = nil;
            const BOOL ok = [inPipe_ sendIORequestWithData:buf
                                          bytesTransferred:&xfer
                                         completionTimeout:timeoutSec
                                                     error:&nsErr];
            const IOReturn code =
                nsErr != nil ? static_cast<IOReturn>(nsErr.code) : kIOReturnSuccess;
            if (ok || code == kIOReturnUnderrun) {
                const int copyLen = std::min<int>(maxLen, static_cast<int>(xfer));
                if (copyLen > 0 && buf != nil && data != nullptr) {
                    std::memcpy(data, buf.bytes, static_cast<std::size_t>(copyLen));
                }
                actualOut = copyLen;
                return UsbPipeStatus::Ok;
            }

            if (isStallCode(code)) {
                error = "IOUSBHost bulk IN stalled (PIPE)";
                return UsbPipeStatus::Stall;
            }
            if (isTimeoutCode(code)) {
                error = "IOUSBHost bulk IN timed out";
                return UsbPipeStatus::Timeout;
            }
            error = "IOUSBHost bulk IN failed (len=" + std::to_string(maxLen) +
                    ", xfer=" + std::to_string(static_cast<unsigned long long>(xfer)) +
                    "): " + formatNsError(nsErr);
            return UsbPipeStatus::IoError;
        }
    }

    bool clearHaltIn(std::string& error) override { return clearPipe(inPipe_, "IN", error); }

    bool clearHaltOut(std::string& error) override { return clearPipe(outPipe_, "OUT", error); }

    bool bomsReset(std::string& error) override {
        @autoreleasepool {
            if (iface_ == nil) {
                error = "IOUSBHost interface is closed.";
                return false;
            }
            IOUSBDeviceRequest req{};
            req.bmRequestType = 0x21u;
            req.bRequest = 0xFFu;
            req.wValue = 0u;
            req.wIndex = static_cast<uint16_t>(ifaceNum_);
            req.wLength = 0u;
            NSError* nsErr = nil;
            const BOOL ok = [iface_ sendDeviceRequest:req
                                                 data:nil
                                     bytesTransferred:nil
                                    completionTimeout:5.0
                                                error:&nsErr];
            if (!ok) {
                if (nsErr != nil && isStallCode(static_cast<IOReturn>(nsErr.code))) {
                    return true;
                }
                error = "IOUSBHost Bulk-Only Mass Storage Reset failed: " + formatNsError(nsErr);
                return false;
            }
            return true;
        }
    }

    void sleepMs(int ms) override {
        if (ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }
    }

  private:
    NSMutableData* acquireIoBuffer(std::size_t len, std::string& error) {
        const auto it = ioBufCache_.find(len);
        if (it != ioBufCache_.end() && it->second != nil && it->second.length >= len) {
            return it->second;
        }
        if (ioBufCache_.size() >= 8u) {
            ioBufCache_.clear();
        }
        NSError* nsErr = nil;
        NSMutableData* buf =
            [iface_ ioDataWithCapacity:static_cast<NSUInteger>(len) error:&nsErr];
        if (buf == nil || buf.length < len || buf.mutableBytes == nullptr) {
            error = "IOUSBHost ioDataWithCapacity(" + std::to_string(len) +
                    ") failed: " + formatNsError(nsErr);
            return nil;
        }
        ioBufCache_[len] = buf;
        return buf;
    }

    bool clearPipe(IOUSBHostPipe* pipe, const char* dir, std::string& error) {
        @autoreleasepool {
            if (pipe == nil) {
                error = std::string("IOUSBHost bulk ") + dir + " pipe is closed.";
                return false;
            }
            NSError* nsErr = nil;
            if (![pipe clearStallWithError:&nsErr]) {
                error = std::string("IOUSBHost clearStallWithError(") + dir +
                        ") failed: " + formatNsError(nsErr);
                return false;
            }
            return true;
        }
    }

    __strong IOUSBHostDevice* dev_ = nil;
    __strong IOUSBHostInterface* iface_ = nil;
    __strong IOUSBHostPipe* inPipe_ = nil;
    __strong IOUSBHostPipe* outPipe_ = nil;
    std::uint8_t ifaceNum_ = 0;
    std::unordered_map<std::size_t, NSMutableData*> ioBufCache_;
};

struct BotEndpointConfig {
    std::uint8_t configValue = 0;
    std::uint8_t interfaceNumber = 0;
    std::uint8_t alternateSetting = 0;
    std::uint8_t bulkInEp = 0;
    std::uint8_t bulkOutEp = 0;
};

bool findBotConfigInDescriptor(const IOUSBConfigurationDescriptor* cfg,
                               BotEndpointConfig& outCfg,
                               std::string* seenIfacesOut = nullptr) {
    if (cfg == nullptr) {
        return false;
    }
    const IOUSBInterfaceDescriptor* ifDesc =
        IOUSBGetNextInterfaceDescriptor(cfg, nullptr);
    while (ifDesc != nullptr) {
        if (seenIfacesOut != nullptr) {
            std::ostringstream oss;
            if (!seenIfacesOut->empty()) {
                *seenIfacesOut += ", ";
            }
            oss << "(class=0x" << std::hex << static_cast<unsigned>(ifDesc->bInterfaceClass)
                << ",proto=0x" << static_cast<unsigned>(ifDesc->bInterfaceProtocol) << std::dec
                << ")";
            *seenIfacesOut += oss.str();
        }
        if (ifDesc->bInterfaceClass == 0x08u && ifDesc->bInterfaceProtocol == 0x50u) {
            std::uint8_t epIn = 0;
            std::uint8_t epOut = 0;
            const IOUSBEndpointDescriptor* ep =
                IOUSBGetNextEndpointDescriptor(cfg, ifDesc, nullptr);
            while (ep != nullptr) {
                if ((ep->bmAttributes & 0x03u) == 0x02u) {
                    if ((ep->bEndpointAddress & 0x80u) != 0u) {
                        if (epIn == 0) {
                            epIn = ep->bEndpointAddress;
                        }
                    } else {
                        if (epOut == 0) {
                            epOut = ep->bEndpointAddress;
                        }
                    }
                }
                ep = IOUSBGetNextEndpointDescriptor(
                    cfg, ifDesc, reinterpret_cast<const IOUSBDescriptorHeader*>(ep));
            }
            if (epIn != 0 && epOut != 0) {
                outCfg.configValue = cfg->bConfigurationValue;
                outCfg.interfaceNumber = ifDesc->bInterfaceNumber;
                outCfg.alternateSetting = ifDesc->bAlternateSetting;
                outCfg.bulkInEp = epIn;
                outCfg.bulkOutEp = epOut;
                return true;
            }
        }
        ifDesc = IOUSBGetNextInterfaceDescriptor(
            cfg, reinterpret_cast<const IOUSBDescriptorHeader*>(ifDesc));
    }
    return false;
}

} // namespace

std::unique_ptr<IUsbBotPipe> openMacIOUSBHostBotPipe(io_service_t usbDeviceService,
                                                     std::uint8_t& outMaxLun,
                                                     std::string& error) {
    @autoreleasepool {
        outMaxLun = 0;
        error.clear();

        if (usbDeviceService == IO_OBJECT_NULL) {
            error = "missing IOUSBHostDevice service handle";
            return nullptr;
        }

        NSError* nsErr = nil;
        IOUSBHostDevice* hostDev =
            [[IOUSBHostDevice alloc] initWithIOService:usbDeviceService
                                               options:IOUSBHostObjectInitOptionsDeviceCapture
                                                 queue:nil
                                                 error:&nsErr
                                       interestHandler:nil];
        if (hostDev == nil) {
            error = "initWithIOService(DeviceCapture) failed: " + formatNsError(nsErr);
            return nullptr;
        }

        auto cleanupDev = [&] {
            if (hostDev != nil) {
                [hostDev destroy];
                hostDev = nil;
            }
        };

        BotEndpointConfig botCfg{};
        bool foundCfg = false;
        std::string seenIfaces;
        const IOUSBDeviceDescriptor* devDesc = hostDev.deviceDescriptor;
        const NSUInteger numConfigs =
            devDesc != nullptr ? static_cast<NSUInteger>(devDesc->bNumConfigurations) : 1u;
        for (NSUInteger cfgIdx = 0; cfgIdx < numConfigs && !foundCfg; ++cfgIdx) {
            const IOUSBConfigurationDescriptor* cfg =
                [hostDev configurationDescriptorWithIndex:cfgIdx error:nil];
            foundCfg = findBotConfigInDescriptor(cfg, botCfg, &seenIfaces);
        }
        if (!foundCfg) {
            foundCfg =
                findBotConfigInDescriptor(hostDev.configurationDescriptor, botCfg, &seenIfaces);
        }
        if (!foundCfg) {
            cleanupDev();
            error = "Hi-MD device does not expose a USB Mass Storage Bulk-Only interface "
                    "(numConfigs=" +
                    std::to_string(static_cast<unsigned long long>(numConfigs)) + ", seen=[" +
                    (seenIfaces.empty() ? "none" : seenIfaces) + "]).";
            return nullptr;
        }

        IOUSBHostInterface* hostIface = nil;

        // Poll the captured device's children for the BOT interface and try to open it.
        auto tryOpenIface = [&](int timeoutMs, std::string& lastIfaceErr) -> bool {
            lastIfaceErr.clear();
            int attempts = 0;
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
            while (hostIface == nil && std::chrono::steady_clock::now() < deadline) {
                io_iterator_t childIter = IO_OBJECT_NULL;
                if (IORegistryEntryGetChildIterator(hostDev.ioService, kIOServicePlane,
                                                    &childIter) == KERN_SUCCESS &&
                    childIter != IO_OBJECT_NULL) {
                    io_registry_entry_t child = IO_OBJECT_NULL;
                    while ((child = IOIteratorNext(childIter)) != IO_OBJECT_NULL) {
                        if (hostIface == nil && IOObjectConformsTo(child, "IOUSBHostInterface")) {
                            std::uint32_t ifNum = 0;
                            if (readChildU32(child, CFSTR("bInterfaceNumber"), ifNum) &&
                                ifNum == botCfg.interfaceNumber) {
                                mach_timespec_t quiet{0, 300000000};
                                (void)IOServiceWaitQuiet(child, &quiet);
                                ++attempts;
                                NSError* ifaceErr = nil;
                                hostIface = [[IOUSBHostInterface alloc]
                                    initWithIOService:child
                                              options:IOUSBHostObjectInitOptionsNone
                                                queue:nil
                                                error:&ifaceErr
                                      interestHandler:nil];
                                if (hostIface == nil) {
                                    lastIfaceErr = formatNsError(ifaceErr);
                                }
                            }
                        }
                        IOObjectRelease(child);
                        if (hostIface != nil) {
                            break;
                        }
                    }
                    IOObjectRelease(childIter);
                }
                if (hostIface == nil) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            }
            if (hostIface == nil) {
                if (lastIfaceErr.empty()) {
                    lastIfaceErr = "interface service not published";
                }
                lastIfaceErr += " (tries=" + std::to_string(attempts) + ", children=[" +
                                describeHostDeviceChildren(hostDev.ioService) + "])";
            }
            return hostIface != nil;
        };

        // Strategy 1: capture already terminated the mass storage driver; open the
        // existing interface without reconfiguring the device.
        std::string stepLog;
        std::string ifaceErr;
        if (!tryOpenIface(1000, ifaceErr)) {
            stepLog += "preconfig: " + ifaceErr;

            // Strategy 2/3: reconfigure without and then with interface matching.
            const BOOL matchModes[2] = {NO, YES};
            for (const BOOL matchMode : matchModes) {
                nsErr = nil;
                const BOOL cfgOk = [hostDev configureWithValue:botCfg.configValue
                                               matchInterfaces:matchMode
                                                         error:&nsErr];
                const std::string label = std::string("cfg(") +
                                          std::to_string(botCfg.configValue) +
                                          (matchMode ? ",match=YES)" : ",match=NO)");
                if (!cfgOk) {
                    stepLog += "; " + label + " failed: " + formatNsError(nsErr);
                    continue;
                }
                if (tryOpenIface(2000, ifaceErr)) {
                    break;
                }
                stepLog += "; " + label + ": " + ifaceErr;
            }
        }

        if (hostIface == nil) {
            cleanupDev();
            error = "open IOUSBHostInterface #" + std::to_string(botCfg.interfaceNumber) +
                    " failed: " + stepLog;
            return nullptr;
        }

        auto cleanupAll = [&] {
            if (hostIface != nil) {
                [hostIface destroy];
                hostIface = nil;
            }
            cleanupDev();
        };

        if (botCfg.alternateSetting != 0u) {
            nsErr = nil;
            if (![hostIface selectAlternateSetting:botCfg.alternateSetting error:&nsErr]) {
                cleanupAll();
                error = "selectAlternateSetting(" + std::to_string(botCfg.alternateSetting) +
                        ") failed: " + formatNsError(nsErr);
                return nullptr;
            }
        }

        nsErr = nil;
        IOUSBHostPipe* inPipe = [hostIface copyPipeWithAddress:botCfg.bulkInEp error:&nsErr];
        if (inPipe == nil) {
            cleanupAll();
            error = "copyPipeWithAddress(IN) failed: " + formatNsError(nsErr);
            return nullptr;
        }

        nsErr = nil;
        IOUSBHostPipe* outPipe = [hostIface copyPipeWithAddress:botCfg.bulkOutEp error:&nsErr];
        if (outPipe == nil) {
            inPipe = nil;
            cleanupAll();
            error = "copyPipeWithAddress(OUT) failed: " + formatNsError(nsErr);
            return nullptr;
        }

        // Best-effort GET_MAX_LUN; Hi-MD always uses LUN 0.
        IOUSBDeviceRequest maxLunReq{};
        maxLunReq.bmRequestType = 0xA1u;
        maxLunReq.bRequest = 0xFEu;
        maxLunReq.wValue = 0u;
        maxLunReq.wIndex = static_cast<uint16_t>(botCfg.interfaceNumber);
        maxLunReq.wLength = 1u;
        NSMutableData* lunBuf = [hostIface ioDataWithCapacity:1 error:nil];
        if (lunBuf != nil) {
            NSUInteger lunBytes = 0;
            NSError* lunErr = nil;
            (void)[hostIface sendDeviceRequest:maxLunReq
                                          data:lunBuf
                              bytesTransferred:&lunBytes
                             completionTimeout:2.0
                                         error:&lunErr];
        }

        outMaxLun = 0;
        return std::make_unique<MacIOUSBHostBotPipe>(hostDev, hostIface, inPipe, outPipe,
                                                     botCfg.interfaceNumber);
    }
}

} // namespace carta

#endif
