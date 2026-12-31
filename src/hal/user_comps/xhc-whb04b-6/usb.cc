/*
   Copyright (C) 2017 Raoul Rubien (github.com/rubienr).

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public
   License as published by the Free Software Foundation; either
   version 2 of the License, or (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the program; if not, write to the Free
   Software Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA
   02111-1307 USA.
 */

#include "./usb.h"

// system includes
#include <assert.h>
#include <iostream>
#include <iomanip>
#include <libusb.h>
#include <unistd.h>

// local library includes
#include <math.h>
#include <rtapi_math.h>

// local includes
#include "./hal.h"
#include "./xhc-whb04b6.h"

using std::endl;

namespace XhcWhb04b6 {

// ----------------------------------------------------------------------
//! This callback function passes received libusb transfer to the object
//! interested in the data.
void usbInputResponseCallback(struct libusb_transfer* transfer)
{
    assert(transfer->user_data != nullptr);
    UsbRawInputListener* receiver = reinterpret_cast<UsbRawInputListener*>(transfer->user_data);
    receiver->onUsbDataReceived(transfer);
}
// ----------------------------------------------------------------------
const ConstantUsbPackages Usb::ConstantPackages;

// ----------------------------------------------------------------------
UsbOutPackageBlock::UsbOutPackageBlock() :
    asBlock()
{
    static_assert(sizeof(UsbOutPackageBlockBuffer) == sizeof(UsbOutPackageBlockFields));
}
// ----------------------------------------------------------------------
UsbInPackageBuffer::UsbInPackageBuffer() :
    asBuffer{0}
{
    static_assert(sizeof(asFields) == sizeof(asBuffer));
}
// ----------------------------------------------------------------------
UsbEmptyPackage::UsbEmptyPackage() :
    UsbInPackage(0x04, 0xff, 0, 0, 0, 0, 0, 0xff)
{
}
// ----------------------------------------------------------------------
bool UsbEmptyPackage::operator==(const UsbInPackage& other) const
{
    // equality constraints: 0x4 0x? 0x0 0x0 0x0 0x0 0x0 0x?
    if ((header == other.header) &&
        // (notAvailable2 == other.notAvailable2) &&
        (buttonKeyCode1 == other.buttonKeyCode1) &&
        (buttonKeyCode2 == other.buttonKeyCode2) &&
        (rotaryButtonFeedKeyCode == other.rotaryButtonFeedKeyCode) &&
        (rotaryButtonAxisKeyCode == other.rotaryButtonAxisKeyCode) &&
        (stepCount == other.stepCount)
        // && (crc == other.crc)
        )
    {
        return true;
    }
    return false;
}
// ----------------------------------------------------------------------
bool UsbEmptyPackage::operator!=(const UsbInPackage& other) const
{
    return !((*this) == other);
}
// ----------------------------------------------------------------------
UsbSleepPackage::UsbSleepPackage() :
    UsbInPackage(0x04, 0xff, 0xff, 0xff, 0xff, 0xff, -127, 0xff)
{
}
// ----------------------------------------------------------------------
bool UsbSleepPackage::operator==(const UsbInPackage& other) const
{
    // equality constraints: 0x4 0x? 0x? 0x? 0x? 0x? 0x? 0x?
    if ((header == other.header)
        // && (notAvailable2 == other.notAvailable2)
        // && (buttonKeyCode1 == other.buttonKeyCode1)
        // && (buttonKeyCode2 == other.buttonKeyCode2)
        // && (rotaryButtonFeedKeyCode == other.rotaryButtonFeedKeyCode)
        // && (rotaryButtonAxisKeyCode == other.rotaryButtonAxisKeyCode)
        // && (stepCount == other.stepCount)
        // && (crc == other.crc)
        )
    {
        return true;
    }
    return false;
}
// ----------------------------------------------------------------------
bool UsbSleepPackage::operator!=(const UsbInPackage& other) const
{
    return !((*this) == other);
}
// ----------------------------------------------------------------------
ConstantUsbPackages::ConstantUsbPackages() :
    sleepPackage(),
    emptyPackage()
{
}
// ----------------------------------------------------------------------
bool Usb::isDeviceOpen() const
{
    return deviceHandle != nullptr;
}
// ----------------------------------------------------------------------
bool Usb::isWaitForPendantBeforeHalEnabled() const
{
    return isWaitWithTimeout;
}
// ----------------------------------------------------------------------
void Usb::setUsbProductId(uint16_t usbProductId)
{
    this->usbProductId = usbProductId;
}
// ----------------------------------------------------------------------
Usb::Usb(const char* name, OnUsbInputPackageListener& onDataReceivedCallback, Hal& hal) :
    sleepState(),
    inputPackageBuffer(),
    outputPackageBuffer(),
    mDataHandler(onDataReceivedCallback),
    mRawDataCallback(usbInputResponseCallback),
    mHal(hal),
    inTransfer(libusb_alloc_transfer(0)),
    outTransfer(libusb_alloc_transfer(0)),
    verboseTxOut(&devNull),
    verboseRxOut(&devNull),
    verboseInitOut(&devNull),
    mName(name)
{
    gettimeofday(&sleepState.mLastWakeupTimestamp, nullptr);
}
// ----------------------------------------------------------------------
void Usb::sendDisplayData()
{
    if(deviceHandle == nullptr)
    {
        std::cerr << endl << "Bug: sendDisplayData: deviceHandle is null!" << endl;
        return;
    }

    outputPackageBuffer.asBlocks.init(&outputPackageData);

    if (mIsSimulationMode)
    {
        *verboseTxOut << "out   0x" << outputPackageBuffer.asBlocks << endl <<
                      std::dec << "out   size " << sizeof(outputPackageBuffer.asBlockArray) << "B " << outputPackageData
                      << endl;
    }

    for (size_t idx = 0; idx < (sizeof(outputPackageBuffer.asBlockArray) / sizeof(UsbOutPackageBlockFields)); idx++)
    {
        UsbOutPackageBlock& block = outputPackageBuffer.asBlockArray[idx];
        size_t blockSize = sizeof(UsbOutPackageBlock);
        // see also
        // http://www.beyondlogic.org/usbnutshell/usb6.shtml
        // http://libusb.sourceforge.net/api-1.0/group__desc.html
        // http://libusb.sourceforge.net/api-1.0/group__misc.html
        int    r         = libusb_control_transfer(deviceHandle,
            // send to hid descriptor: bmRequestType == LIBUSB_DT_HID == 0x21 == (interface | endpoint)
                                                   LIBUSB_DT_HID,
            // bRequest == LIBUSB_REQUEST_SET_CONFIGURATION == 0x09 == set configuration
                                                   LIBUSB_REQUEST_SET_CONFIGURATION,
            // wValue: if bRequest == LIBUSB_REQUEST_SET_CONFIGURATION the configuration value
                                                   0x0306,
            // wIndex, device interface number
                                                   0x00,
            // data to transmit
                                                   block.asBuffer.asBytes,
            // wLength, data length
                                                   blockSize,
            // transfer timeout[ms]: libusb reads 0 as "wait forever", which
            // blocks this thread - and the jog dial with it - when a receiver
            // stops completing the transfer. A deadline turns that stall into
            // an error the reconnect path can act on.
                                                   1000);

        if (r < 0)
        {
            std::cerr << "transmission failed, try to reconnect ..." << endl;
            transferFailed = true;
            return;
        }
    }
}
// ----------------------------------------------------------------------
void UsbOutPackageAxisCoordinate::setCoordinate(const float& coordinate)
{
    float coordinateAbs = fabs(coordinate);
    if (coordinate == coordinateAbs)
    {
        coordinateSign = 0;
    }
    else
    {
        coordinateSign = 1;
    }

    uint32_t scaledCoordinate = static_cast<uint32_t>(rint(coordinateAbs * 10000.0));
    integerValue  = static_cast<uint16_t>(scaledCoordinate / 10000);
    fractionValue = static_cast<uint16_t>(scaledCoordinate % 10000);
}
// ----------------------------------------------------------------------
void UsbOutPackageAxisCoordinate::clear()
{
    integerValue   = 0;
    fractionValue  = 0;
    coordinateSign = 0;
}
// ----------------------------------------------------------------------
std::ostream& operator<<(std::ostream& os, const UsbOutPackageAxisCoordinate& coordinate)
{
    std::ios init(NULL);
    init.copyfmt(os);
    os << ((coordinate.coordinateSign == 1) ? "-" : "+") << std::setfill('0')
       << std::setw(4) << static_cast<unsigned short>(coordinate.integerValue) << "."
       << std::setw(4) << static_cast<unsigned short>(coordinate.fractionValue);

    os.copyfmt(init);
    return os;
}
// ----------------------------------------------------------------------
UsbOutPackageBlockFields::UsbOutPackageBlockFields() :
    reportId(0x06),
    __padding0(0),
    __padding1(0),
    __padding2(0),
    __padding3(0),
    __padding4(0),
    __padding5(0),
    __padding6(0)
{
}
// ----------------------------------------------------------------------
void UsbOutPackageBlockFields::init(const void* data)
{
    reportId   = 0x06;
    __padding0 = reinterpret_cast<const uint8_t*>(data)[0];
    __padding1 = reinterpret_cast<const uint8_t*>(data)[1];
    __padding2 = reinterpret_cast<const uint8_t*>(data)[2];
    __padding3 = reinterpret_cast<const uint8_t*>(data)[3];
    __padding4 = reinterpret_cast<const uint8_t*>(data)[4];
    __padding5 = reinterpret_cast<const uint8_t*>(data)[5];
    __padding6 = reinterpret_cast<const uint8_t*>(data)[6];
}
// ----------------------------------------------------------------------
std::ostream& operator<<(std::ostream& os, const UsbOutPackageBlockFields& block)
{
    std::ios init(NULL);
    init.copyfmt(os);

    os << std::hex << std::setfill('0') << std::setw(2) << static_cast<unsigned short>(block.reportId) << std::setw(2)
       << static_cast<unsigned short>(block.__padding0) << std::setw(2) << static_cast<unsigned short>(block.__padding1)
       << std::setw(2) << static_cast<unsigned short>(block.__padding2) << std::setw(2)
       << static_cast<unsigned short>(block.__padding3) << std::setw(2) << static_cast<unsigned short>(block.__padding4)
       << std::setw(2) << static_cast<unsigned short>(block.__padding5) << std::setw(2)
       << static_cast<unsigned short>(block.__padding6);

    os.copyfmt(init);
    return os;
}
// ----------------------------------------------------------------------
UsbOutPackageBlocks::UsbOutPackageBlocks() :
    block0(),
    block1(),
    block2()
{
}
// ----------------------------------------------------------------------
void UsbOutPackageBlocks::init(const UsbOutPackageData* data)
{
    const uint8_t* d = reinterpret_cast<const uint8_t*>(data);
    block0.init(d += 0);
    block1.init(d += 7);
    block2.init(d += 7);
}
// ----------------------------------------------------------------------
std::ostream& operator<<(std::ostream& os, const UsbOutPackageBlocks& blocks)
{
    return os << blocks.block0 << " " << blocks.block1 << " " << blocks.block2;
}
// ----------------------------------------------------------------------
UsbOutPackageData::UsbOutPackageData()
{
    clear();
}
// ----------------------------------------------------------------------
void UsbOutPackageData::clear()
{
    header = 0xfdfe;
    //! \sa WhbContext::printCrcDebug(const UsbInPackage&, const UsbOutPackageData&)
    seed   = 0xfe;
    displayModeFlags.asByte = 0;

    row1Coordinate.clear();
    row2Coordinate.clear();
    row3Coordinate.clear();

    feedRate     = 0;
    spindleFeedRate = 0;
    padding      = 0;
}
// ----------------------------------------------------------------------
std::ostream& operator<<(std::ostream& os, const UsbOutPackageData& data)
{
    std::ios init(NULL);
    init.copyfmt(os);

    bool enableMultiLine = false;
    if (enableMultiLine)
    {
        os << std::hex << std::setfill('0') << "header       0x" << std::setw(2) << data.header << endl
           << "day of month   0x"
           << std::setw(2)
           << static_cast<unsigned short>(data.seed) << endl << "status 0x" << std::setw(2)
           << static_cast<unsigned short>(data.displayModeFlags.asByte) << endl << std::dec << "coordinate1  "
           << data.row1Coordinate << endl << "coordinate2  " << data.row2Coordinate << endl << "coordinate3  "
           << data.row3Coordinate << endl << "feed rate        " << data.feedRate << endl << "spindle feed rate      "
           << data.spindleFeedRate;
    }
    else
    {
        os << std::hex << std::setfill('0') << "hdr 0x" << std::setw(4) << data.header << " dom 0x" << std::setw(2)
           << static_cast<unsigned short>(data.seed) << " status 0x" << std::setw(2)
           << static_cast<unsigned short>(data.displayModeFlags.asByte) << std::dec << " coord1 "
           << data.row1Coordinate << " coord2 " << data.row2Coordinate << " coord3 "
           << data.row3Coordinate << " feed " << std::setw(4) << data.feedRate << " spindle feed rate "
           << std::setw(5) << data.spindleFeedRate;
    }
    os.copyfmt(init);
    return os;
}
// ----------------------------------------------------------------------
UsbOutPackageBuffer::UsbOutPackageBuffer() :
    asBlocks()
{
    if (false)
    {
        std::cout << "sizeof usb data " << sizeof(UsbOutPackageData) << endl
                  << " blocks count   " << sizeof(UsbOutPackageBlocks) / sizeof(UsbOutPackageBlockFields) << endl
                  << " sizeof block   " << sizeof(UsbOutPackageBlockFields) << endl
                  << " sizeof blocks  " << sizeof(UsbOutPackageBlocks) << endl
                  << " sizeof array   " << sizeof(asBlockArray) << endl
                  << " sizeof package " << sizeof(UsbOutPackageData) << endl;
    }
    static_assert(sizeof(UsbOutPackageBlocks) == sizeof(asBlockArray));
    constexpr size_t blocksCount = sizeof(UsbOutPackageBlocks) / sizeof(UsbOutPackageBlockFields);
    static_assert((sizeof(UsbOutPackageData) + blocksCount) == sizeof(UsbOutPackageBlocks));
}
// ----------------------------------------------------------------------
UsbInPackage::UsbInPackage() :
    header(0),
    randomByte(0),
    buttonKeyCode1(0),
    buttonKeyCode2(0),
    rotaryButtonFeedKeyCode(0),
    rotaryButtonAxisKeyCode(0),
    stepCount(0),
    crc(0)
{
}
// ----------------------------------------------------------------------
UsbInPackage::UsbInPackage(const uint8_t notAvailable1, const uint8_t notAvailable2, const uint8_t buttonKeyCode1,
                           const uint8_t buttonKeyCode2, const uint8_t rotaryButtonFeedKeyCode,
                           const uint8_t rotaryButtonAxisKeyCode, const int8_t stepCount, const uint8_t crc) :
    header(notAvailable1),
    randomByte(notAvailable2),
    buttonKeyCode1(buttonKeyCode1),
    buttonKeyCode2(buttonKeyCode2),
    rotaryButtonFeedKeyCode(rotaryButtonFeedKeyCode),
    rotaryButtonAxisKeyCode(rotaryButtonAxisKeyCode),
    stepCount(stepCount),
    crc(crc)
{
}
// ----------------------------------------------------------------------
void Usb::setSimulationMode(bool isSimulationMode)
{
    mIsSimulationMode = isSimulationMode;
}
// ----------------------------------------------------------------------
void Usb::setIsRunning(bool enableRunning)
{
    mIsRunning = enableRunning;
}
// ----------------------------------------------------------------------
void Usb::requestTermination()
{
    mIsRunning = false;
}
// ----------------------------------------------------------------------
bool Usb::setupAsyncTransfer()
{
    assert(inTransfer != nullptr);
    if(deviceHandle == nullptr)
    {
        std::cerr << endl << "Bug: setupAsyncTransfer: deviceHandle is null!" << endl;
        return false;
    }

    libusb_fill_interrupt_transfer(inTransfer, deviceHandle,
                              (0x1 | LIBUSB_ENDPOINT_IN), inputPackageBuffer.asBuffer,
                              sizeof(inputPackageBuffer.asBuffer), mRawDataCallback,
        //! pass this object as callback data
                              static_cast<void*>(this),
        //! timeout[ms]
                              750);
    int r = libusb_submit_transfer(inTransfer);
    if(r != 0)
    {
        std::cerr << "libusb_submit_transfer failed with " << r << endl;
        mDoReconnect = true;
        return false;
    }
    else
    {
        return true;
    }
}
// ----------------------------------------------------------------------
void Usb::onUsbDataReceived(struct libusb_transfer* transfer)
{
    assert(mHal.isInitialized());

    //DO NOT call close from here, it is a callback from libusb
    //and will deadlock!!

    int      expectedPackageSize = static_cast<int>(sizeof(UsbInPackage));
    std::ios init(NULL);
    init.copyfmt(*verboseTxOut);
    switch (transfer->status)
    {
        case (LIBUSB_TRANSFER_COMPLETED):
            // sleep mode was previously detected, drop current package
            if (sleepState.mDropNextInPackage)
            {
                if (Usb::ConstantPackages.sleepPackage != inputPackageBuffer.asFields)
                {
                    *verboseTxOut << "expected sleep package starting with " << std::hex << std::setfill('0')
                                  << std::setw(2)
                                  << static_cast<unsigned short>(Usb::ConstantPackages.sleepPackage.header)
                                  << " but got " << std::hex << std::setfill('0') << std::setw(2)
                                  << static_cast<unsigned short>(inputPackageBuffer.asFields.header) << endl;
                    verboseTxOut->copyfmt(init);
                }

                sleepState.mDropNextInPackage = false;
                goto ___TRUNCATE_PACKAGE;
            }

            if (transfer->actual_length == expectedPackageSize)
            {
                //! detect pendant going to sleep:
                //! when powering off pedant sends two packages
                //! 1st: \ref UsbEmptyPackage
                //! 2nd: \ref UsbSleepPackage
                if (Usb::ConstantPackages.emptyPackage == inputPackageBuffer.asFields)
                {
                    sleepState.mDropNextInPackage = true;
                    mHal.setIsPendantSleeping(true);
                    if (mIsSimulationMode)
                    {
                        struct timeval now;
                        gettimeofday(&now, nullptr);
                        *verboseTxOut << "event going to sleep: device was idle for "
                                      << (now.tv_sec - sleepState.mLastWakeupTimestamp.tv_sec) << " seconds" << endl;
                    }
                }
                    // on regular package
                else
                {
                    if (mHal.getIsPendantSleeping())
                    {
                        mHal.setIsPendantSleeping(false);
                        if (mIsSimulationMode)
                        {
                            struct timeval now;
                            gettimeofday(&now, nullptr);
                            *verboseTxOut << "woke up: device was sleeping for "
                                          << (now.tv_sec - sleepState.mLastWakeupTimestamp.tv_sec) << " seconds" << endl;
                        }
                        gettimeofday(&sleepState.mLastWakeupTimestamp, nullptr);
                    }
                }
                // pass structured transfer to usb data handler
                mDataHandler.onInputDataReceived(inputPackageBuffer.asFields);
            }
            else
            {
                std::cerr << "received unexpected package size: expected=" << (transfer->actual_length) << ", current="
                          << expectedPackageSize << endl;
            }

            if (mIsRunning)
            {
                if(!setupAsyncTransfer())
                {
                    transferFailed = true;
                }
            }

            break;

        ___TRUNCATE_PACKAGE:
        case (LIBUSB_TRANSFER_TIMED_OUT):
            if (mIsRunning)
            {
                if(!setupAsyncTransfer())
                {
                    transferFailed = true;
                }
            }
            break;

        case (LIBUSB_TRANSFER_CANCELLED):
            break;

        case (LIBUSB_TRANSFER_STALL):
        case (LIBUSB_TRANSFER_NO_DEVICE):
        case (LIBUSB_TRANSFER_OVERFLOW):
        case (LIBUSB_TRANSFER_ERROR):
            std::cerr << "transfer error: " << transfer->status << endl;
            transferFailed = true;
            break;

        default:
            std::cerr << "unknown transfer status: " << transfer->status << endl;
            transferFailed = true;
            break;
    }
}
// ----------------------------------------------------------------------
Usb::~Usb()
{
    if(deviceHandle != nullptr)
    {
        close();
    }
    libusb_free_transfer(inTransfer);
    libusb_free_transfer(outTransfer);
}
// ----------------------------------------------------------------------
void Usb::enableVerboseTx(bool enable)
{
    if (enable)
    {
        verboseTxOut = &std::cout;
    }
    else
    {
        verboseTxOut = &devNull;
    }
}
// ----------------------------------------------------------------------
void Usb::enableVerboseRx(bool enable)
{
    if (enable)
    {
        verboseRxOut = &std::cout;
    }
    else
    {
        verboseRxOut = &devNull;
    }
}
// ----------------------------------------------------------------------
void Usb::enableVerboseInit(bool enable)
{
    if (enable)
    {
        verboseInitOut = &std::cout;
    }
    else
    {
        verboseInitOut = &devNull;
    }
}
// ----------------------------------------------------------------------
Usb::InitStatus Usb::init()
{
    if(context != nullptr)
    {
        std::cerr << endl << "Bug: Not cleaned up context properly before calling init again!" << endl;
    }
    if(deviceHandle != nullptr)
    {
        std::cerr << endl << "Bug: Not cleaned up deviceHandle properly before calling init again!" << endl;
    }
    if (mDoReconnect)
    {
        int pauseSecs = 3;
        *verboseInitOut << "init  pausing " << pauseSecs << "s, waiting for device to be gone ...";
        while ((pauseSecs--) >= 0)
        {
            *verboseInitOut << "." << std::flush;
            sleep(1);
        }
        mDoReconnect=false;
        *verboseInitOut << " done" << endl;
    }

    *verboseInitOut << "init  usb context ...";
    int r = libusb_init(&context); //This function is deprecated. However, Debian 12 doesn't have it, so we leave it in for now.
    if (r != 0)
    {
        std::cerr << endl << "failed to initialize usb context" << endl;
        mDoReconnect=true;
        return InitStatus::RETRY;
    }
    *verboseInitOut << " ok" << endl;

    /* not available in older versions of lubusb
    libusb_log_level logLevel = LIBUSB_LOG_LEVEL_INFO;
    //logLevel = LIBUSB_LOG_LEVEL_DEBUG;
    libusb_set_debug(context, logLevel);
    */

    std::ios init(NULL);
    init.copyfmt(*verboseInitOut);
    if (isWaitWithTimeout)
    {
        *verboseInitOut << "init  waiting maximum " << static_cast<unsigned short>(mWaitSecs) << "s for device "
                        << mName << " vendorId=0x" << std::hex << std::setfill('0') << std::setw(2) << usbVendorId
                        << " productId=0x" << std::setw(2) << usbProductId << " ...";
    }
    else
    {
        *verboseInitOut << "init  not waiting for device " << mName
                        << " vendorId=0x" << std::hex << std::setfill('0') << std::setw(2) << usbVendorId
                        << " productId=0x" << std::setw(2) << usbProductId << std::dec
                        << ", will continue in " << static_cast<unsigned short>(mWaitSecs) << "s ...";
    }
    verboseInitOut->copyfmt(init);

    do
    {
        libusb_device** devicesReference;
        ssize_t devicesCount = libusb_get_device_list(context, &devicesReference);
        if (devicesCount < 0)
        {
            std::cerr << endl << "failed to get device list" << endl;
            closeLibusb();
            mDoReconnect=true;
            return InitStatus::RETRY;
        }

        deviceHandle = libusb_open_device_with_vid_pid(context, usbVendorId, usbProductId);
        libusb_free_device_list(devicesReference, 1);
        *verboseInitOut << "." << std::flush;
        if (deviceHandle == nullptr)
        {
            *verboseInitOut << "." << std::flush;
            if (isWaitWithTimeout)
            {
                *verboseInitOut << "." << std::flush;
                if ((mWaitSecs--) <= 0)
                {
                    std::cerr << endl << "Configured timeout exceeded, exiting" << endl;
                    closeLibusb();
                    return InitStatus::EXIT;
                }
            }
            sleep(1);
        }
    } while (deviceHandle == nullptr && mIsRunning);

    if (deviceHandle != nullptr)
    {
        *verboseInitOut << " ok" << endl
                        << "init  " << mName << " device found" << endl;
        *verboseInitOut << "init  detaching active kernel driver ...";
        r = libusb_kernel_driver_active(deviceHandle, 0);
        if (r == 1)
        {
            r = libusb_detach_kernel_driver(deviceHandle, 0);
            if(r < 0)
            {
                std::cerr << "libusb_detach_kernel_driver failed with " << r << endl;
                closeHandle();
                closeLibusb();
                mDoReconnect=true;
                return InitStatus::RETRY;
            }
            *verboseInitOut << " ok" << endl;
        }
        else if(r == 0)
        {
            *verboseInitOut << " already detached" << endl;
        }
        else
        {
            std::cerr << "libusb_kernel_driver_active failed with " << r << endl;
            closeHandle();
            closeLibusb();
            mDoReconnect=true;
            return InitStatus::RETRY;
        }
        *verboseInitOut << "init  claiming interface ...";
        r = libusb_claim_interface(deviceHandle, 0);
        if (r != 0)
        {
            std::cerr << endl << "failed to claim interface" << endl;
            closeHandle();
            closeLibusb();
            mDoReconnect=true;
            return InitStatus::RETRY;
        }
        *verboseInitOut << " ok" << endl;
    }
    return InitStatus::OK;
}
// ----------------------------------------------------------------------
void Usb::process()
{
    if(context == nullptr)
    {
        std::cerr << endl << "Bug: process context is closed!" << endl;
        return;
    }

    struct timeval timeout;
    timeout.tv_sec  = 0;
    timeout.tv_usec = 200 * 1000;

    int r = libusb_handle_events_timeout_completed(context, &timeout, nullptr);
    //LIBUSB_ERROR_INTERRUPTED can happen on shutdown signal and is fine
    if(r != 0 && r != LIBUSB_ERROR_INTERRUPTED)
    {
        std::cerr << endl << "Error: process() libusb_handle_events_timeout_completed returned " << r << endl;
    }

    if(transferFailed)
    {
        close();
        transferFailed = false;
        mDoReconnect = true;
    }
}
// ----------------------------------------------------------------------
void Usb::closeHandle()
{
    if(deviceHandle == nullptr)
    {
        std::cerr << endl << "Bug: closeHandle already closed!" << endl;
        return;
    }
    libusb_close(deviceHandle);
    deviceHandle = nullptr;
}
// ----------------------------------------------------------------------
void Usb::closeLibusb()
{
    if(context == nullptr)
    {
        std::cerr << endl << "Bug: closeLibusb already closed!" << endl;
        return;
    }
    // A submitted transfer keeps a reference to its device until it is freed or
    // submitted again. Drop it while the context still exists.
    libusb_free_transfer(inTransfer);
    inTransfer = libusb_alloc_transfer(0);
    libusb_exit(context);
    context = nullptr;
}
// ----------------------------------------------------------------------
void Usb::close()
{
    if(context == nullptr)
    {
        std::cerr << endl << "Bug: close context already closed!" << endl;
        return;
    }
    if(deviceHandle == nullptr)
    {
        std::cerr << endl << "Bug: close deviceHandle already closed!" << endl;
        return;
    }
    // Cancel the input transfer so it is not in flight, nor resubmitted by its
    // callback, when closeLibusb() frees it.
    for (int i = 0; i < 10; i++)
    {
        int c = libusb_cancel_transfer(inTransfer);
        struct timeval tvc;
        tvc.tv_sec  = 0;
        tvc.tv_usec = 100 * 1000;
        libusb_handle_events_timeout_completed(context, &tvc, nullptr);
        if (c == LIBUSB_ERROR_NOT_FOUND)
        {
            break;
        }
    }
    struct timeval tv;
    tv.tv_sec  = 1;
    tv.tv_usec = 0;
    int r = libusb_handle_events_timeout_completed(context, &tv, nullptr);
    if(r != 0)
    {
        std::cerr << endl << "Error: close() libusb_handle_events_timeout_completed returned " << r << endl;
    }
    r = libusb_release_interface(deviceHandle, 0);
    if(r != 0 && r != LIBUSB_ERROR_NO_DEVICE)
    {
        std::cerr << endl << "Error: close() libusb_release_interface returned " << r << endl;
    }
    closeHandle();
    closeLibusb();
}
// ----------------------------------------------------------------------
void Usb::setWaitWithTimeout(uint8_t waitSecs)
{
    mWaitSecs         = waitSecs;
    if (mWaitSecs > 0)
    {
        isWaitWithTimeout = true;
        return;
    }
    isWaitWithTimeout = false;
}
// ----------------------------------------------------------------------
UsbOutPackageData& Usb::getOutputPackageData()
{
    return outputPackageData;
}
// ----------------------------------------------------------------------
SleepDetect::SleepDetect() :
    mDropNextInPackage(false),
    mLastWakeupTimestamp()
{
}
// ----------------------------------------------------------------------
UsbRawInputListener::~UsbRawInputListener()
{
}
// ----------------------------------------------------------------------
OnUsbInputPackageListener::~OnUsbInputPackageListener()
{
}
}
