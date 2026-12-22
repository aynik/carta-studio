#pragma once

#if defined(__APPLE__)

#include "HiMdScsiTransport.h"

#include <IOKit/IOKitLib.h>

#include <cstdint>
#include <memory>
#include <string>

namespace carta {

std::unique_ptr<IUsbBotPipe> openMacIOUSBHostBotPipe(io_service_t usbDeviceService,
                                                     std::uint8_t& outMaxLun,
                                                     std::string& error);

} // namespace carta

#endif
