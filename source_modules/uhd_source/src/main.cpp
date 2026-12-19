#include "device.h"
#include "devices.h"
#include "uhd_device.h"

#include "config.h"
#include "core.h"
#include "dsp/stream.h"
#include "dsp/types.h"
#include "gui/style.h"
#include "json.hpp"
#include "module.h"
#include "signal_path/source.h"
#include "signal_path/signal_path.h"

#include <uhd/utils/log.hpp>
#include <uhd/version.hpp>

#if __has_include(<uhd/utils/log_add_impl.hpp>) || (UHD_VERSION < 4110000)
#include <uhd/utils/log_add.hpp>
#else
// UHD 4.11 installs log_add.hpp, but not the log_add_impl.hpp it includes
namespace uhd { namespace log {
    using log_fn_t = std::function<void(const uhd::log::detail::logging_info&)>;
    UHD_API void add_logger(const std::string& key, log_fn_t logger_fn);
}} // namespace uhd::log
#endif

#include <utils/flog.h>

#include <chrono>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <memory>
#include <thread>
#include <vector>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "uhd_source",
    /* Description:     */ "UHD source module for SDR++",
    /* Author:          */ "",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

ConfigManager config;

namespace {
    //! Conditionally append find_all=1 if the key isn't there yet
    uhd::device_addr_t append_findall(const uhd::device_addr_t& device_args) {
        uhd::device_addr_t new_device_args(device_args);
        if (!new_device_args.has_key("find_all")) {
            new_device_args.set("find_all", "1");
        }

        return new_device_args;
    }

    // Last info or higher UHD message, shown as progress while a device is searched for or
    // opened (e.g. "Loading FPGA image: usrp_b205mini_fpga.bin..."). Written by UHD's logging thread.
    std::mutex uhdStatusMutex;
    std::string uhdStatus;

    void setUhdStatus(std::string status) {
        std::lock_guard<std::mutex> lock(uhdStatusMutex);
        uhdStatus = std::move(status);
    }

    std::string getUhdStatus() {
        std::lock_guard<std::mutex> lock(uhdStatusMutex);
        return uhdStatus;
    }

    // Reduces paths to the file name, image paths are too long for the menu
    std::string stripPaths(const std::string& message) {
        std::string result;
        size_t pos = 0;
        while (pos < message.size()) {
            size_t end = message.find(' ', pos);
            if (end == std::string::npos) { end = message.size(); }
            std::string word = message.substr(pos, end - pos);
            const size_t separator = word.find_last_of("/\\");
            if ((separator != std::string::npos) && (separator + 1 < word.size())) {
                word = word.substr(separator + 1);
            }
            result += word;
            if (end < message.size()) { result.push_back(' '); }
            pos = end + 1;
        }
        return result;
    }

    // Routes UHD's log messages into the SDR++ log instead of UHD's own console output.
    // The callback runs on UHD's logging thread.
    void forwardUhdLogs() {
        // the generic lambda compiles against UHD < 4.11 (logging_info) and >= 4.11 (detail::logging_info)
        uhd::log::log_fn_t logger = [](const auto& info) {
            std::string message = info.message;
            while (!message.empty() && std::isspace(static_cast<unsigned char>(message.back()))) {
                message.pop_back();
            }
            if ((info.verbosity >= uhd::log::info) && (info.verbosity <= uhd::log::fatal) && !message.empty()) {
                setUhdStatus(stripPaths(message));
            }
            switch (info.verbosity) {
            case uhd::log::trace:
            case uhd::log::debug:
                flog::debug("UHD [{0}] {1}", info.component, message);
                break;
            case uhd::log::info:
                flog::info("UHD [{0}] {1}", info.component, message);
                break;
            case uhd::log::warning:
                flog::warn("UHD [{0}] {1}", info.component, message);
                break;
            case uhd::log::error:
            case uhd::log::fatal:
                flog::error("UHD [{0}] {1}", info.component, message);
                break;
            default:
                break;
            }
        };
        uhd::log::add_logger("sdrpp", logger);
        uhd::log::set_console_level(uhd::log::off);
    }

    std::string formatRate(double hz) {
        char buf[64];
        if (hz >= 1e6) {
            std::snprintf(buf, sizeof(buf), "%.6g MHz", hz / 1e6);
        }
        else {
            std::snprintf(buf, sizeof(buf), "%.6g kHz", hz / 1e3);
        }
        return buf;
    }

    // ImGui combo items are separated by '\0'
    template <typename Container, typename Format>
    std::string toComboString(const Container& items, Format&& format) {
        std::string result;
        for (const auto& item : items) {
            result += format(item);
            result.push_back('\0');
        }
        return result;
    }

    int closestIndex(const std::vector<double>& values, double value) {
        int best = 0;
        for (int i = 1; i < static_cast<int>(values.size()); ++i) {
            if (std::abs(values[i] - value) < std::abs(values[best] - value)) {
                best = i;
            }
        }
        return best;
    }

    template <typename T>
    int indexOf(const std::vector<T>& values, const T& value) {
        const auto it = std::find(values.begin(), values.end(), value);
        return (it != values.end()) ? static_cast<int>(std::distance(values.begin(), it)) : -1;
    }

    struct OtwFormat {
        const char* value;
        const char* label;
    };
    const std::vector<OtwFormat> OTW_FORMATS = {
        { "sc16", "16 bit (sc16)" },
        { "sc12", "12 bit (sc12)" },
        { "sc8", "8 bit (sc8)" },
    };
} // namespace

class UHDSourceModule : public ModuleManager::Instance {
public:
    UHDSourceModule(std::string name) : name(std::move(name)) {
        sourceHandler.ctx = this;
        sourceHandler.selectHandler = &UHDSourceModule::selectHandler;
        sourceHandler.deselectHandler = &UHDSourceModule::deselectHandler;
        sourceHandler.menuHandler = &UHDSourceModule::menuHandler;
        sourceHandler.startHandler = &UHDSourceModule::startHandler;
        sourceHandler.stopHandler = &UHDSourceModule::stopHandler;
        sourceHandler.tuneHandler = &UHDSourceModule::tuneHandler;
        sourceHandler.stream = &stream;

        // Discovery can block for a long time (e.g. while UHD uploads firmware to a
        // B2xx), so it runs in the background to not stall the application startup.
        runInBackground(BackgroundTask::Kind::InitialDiscovery, [](BackgroundTask& task) {
            task.addrs = queryUHDDevices();
        });

        sigpath::sourceManager.registerSource("UHD", &sourceHandler);
    }

    ~UHDSourceModule() {
        sigpath::sourceManager.unregisterSource("UHD");
    }

    void postInit() {
        flog::debug("UHDSourceModule::postInit");
    }

    void enable() {
        flog::debug("UHDSourceModule::enable");
        enabled = true;
    }

    void disable() {
        flog::debug("UHDSourceModule::disable");
        enabled = false;
    }

    bool isEnabled() {
        flog::debug("UHDSourceModule::isEnabled");
        return enabled;
    }

    static const std::string DEVICE_FIELD;
    static const std::string DEVICES_FIELD;

private:
    // A device search or open running in a background thread. Only one runs at a time,
    // UHD isn't meant to find and make devices concurrently.
    struct BackgroundTask {
        enum class Kind { InitialDiscovery, Refresh, Open };

        explicit BackgroundTask(Kind kind) : kind(kind) {}

        const Kind kind;
        std::mutex mutex;
        bool done = false;
        // results, only accessed by the worker until done is set
        uhd::device_addrs_t addrs;         // discovery
        std::unique_ptr<UHDDevice> device; // open, null on failure
        std::string error;                 // open
    };

    // SourceHandler
    static void menuHandler(void* ctx) {
        UHDSourceModule* _this = (UHDSourceModule*)ctx;
        _this->pollTask();
        const float menuWidth = ImGui::GetContentRegionAvail().x;
        const std::string concatenatedDeviceList = _this->getDeviceListString();

        // UHD isn't used concurrently, so device selection waits for a running search or open
        const bool busy = _this->task != nullptr;
        if (_this->receiving || busy) { style::beginDisabled(); }

        const std::string deviceName(_this->devices.at(_this->deviceIndex).serial());

        ImGui::SetNextItemWidth(menuWidth);
        if (ImGui::Combo(CONCAT("##_uhd_dev_sel_", deviceName), &_this->deviceIndex, concatenatedDeviceList.c_str())) {
            flog::debug("selected device index is {0}", std::to_string(_this->deviceIndex));
            openUHDDevice(ctx);
            config.acquire();
            config.conf[DEVICE_FIELD] = _this->devices.at(_this->deviceIndex).serial();
            config.release(true);
        }

        if (ImGui::Button(CONCAT("Refresh##uhd_refresh_", deviceName), ImVec2(menuWidth, 0))) {
            _this->runInBackground(BackgroundTask::Kind::Refresh, [](BackgroundTask& task) {
                task.addrs = queryUHDDevices();
            });
        }

        const bool validDeviceOpen = _this->uhdDevice && _this->uhdDevice->isOpen();

        if (_this->receiving || busy) { style::endDisabled(); }

        if (busy) {
            _this->drawBusyStatus();
        }
        else if (!_this->openError.empty()) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "%s", _this->openError.c_str());
            ImGui::PopTextWrapPos();
        }

        if (!validDeviceOpen) {
            _this->resetSettings();
            _this->clearLists();
            style::beginDisabled();
        }

        // the stream is bound to a channel and the remaining settings take effect when opening
        // the device or creating the stream, so they can't be changed while receiving
        if (_this->receiving) { style::beginDisabled(); }

        ImGui::LeftLabel("Channel");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::Combo(CONCAT("##uhd_chan_", deviceName), &_this->rxChannelIndex, _this->channelListString.c_str())) {
            if (validDeviceOpen) {
                _this->saveSetting(CHANNEL_INDEX_FIELD, _this->rxChannelIndex);
                _this->updateLists();
                _this->applySettings();
            }
        }

        if (!_this->masterClockRates.empty()) {
            ImGui::LeftLabel("Master clock");
            ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
            if (ImGui::Combo(CONCAT("##uhd_mcr_", deviceName), &_this->masterClockRateIndex, _this->masterClockRateListString.c_str())) {
                if (validDeviceOpen) {
                    // index 0 is the device default
                    _this->masterClockRate = (_this->masterClockRateIndex > 0) ? _this->masterClockRates[_this->masterClockRateIndex - 1] : 0.0;
                    _this->saveSetting(MASTER_CLOCK_RATE_FIELD, _this->masterClockRate);
                    // the master clock rate is a device argument, so it needs a reopen
                    openUHDDevice(ctx);
                }
            }
            // checked again, the reopen above may have failed
            if (_this->uhdDevice && ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Current master clock rate: %s%s\nDefault lets the device choose.",
                                  formatRate(_this->uhdDevice->getMasterClockRate()).c_str(),
                                  _this->uhdDevice->isAutoMasterClockRate() ? " (follows the sample rate)" : "");
            }
        }

        if (_this->clockSources.size() > 1) {
            ImGui::LeftLabel("Clock source");
            ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
            if (ImGui::Combo(CONCAT("##uhd_clock_source_", deviceName), &_this->clockSourceIndex, _this->clockSourceListString.c_str())) {
                if (validDeviceOpen) {
                    _this->clockSource = _this->clockSources[_this->clockSourceIndex];
                    _this->uhdDevice->setClockSource(_this->clockSource);
                    _this->saveSetting(CLOCK_SOURCE_FIELD, _this->clockSource);
                    _this->pollSensors(true);
                }
            }
        }

        if (_this->timeSources.size() > 1) {
            ImGui::LeftLabel("Time source");
            ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
            if (ImGui::Combo(CONCAT("##uhd_time_source_", deviceName), &_this->timeSourceIndex, _this->timeSourceListString.c_str())) {
                if (validDeviceOpen) {
                    _this->timeSource = _this->timeSources[_this->timeSourceIndex];
                    _this->uhdDevice->setTimeSource(_this->timeSource);
                    _this->saveSetting(TIME_SOURCE_FIELD, _this->timeSource);
                    _this->pollSensors(true);
                }
            }
        }

        ImGui::LeftLabel("Wire format");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::Combo(CONCAT("##uhd_otw_format_", deviceName), &_this->otwFormatIndex, _this->otwFormatListString.c_str())) {
            if (validDeviceOpen) {
                _this->otwFormat = OTW_FORMATS[_this->otwFormatIndex].value;
                _this->uhdDevice->setOtwFormat(_this->otwFormat);
                _this->saveSetting(OTW_FORMAT_FIELD, _this->otwFormat);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Sample format between device and computer.\n"
                              "Fewer bits allow higher sample rates over USB or a slow network link at the cost of dynamic range.\n"
                              "sc12 is only supported by B2xx devices, unsupported formats fall back to sc16.");
        }

        if (_this->receiving) { style::endDisabled(); }

        if (validDeviceOpen) {
            _this->pollSensors(false);
            _this->drawSensorStatus();
        }

        ImGui::LeftLabel("Sample rate");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::Combo(CONCAT("##uhd_sample_rate_", deviceName), &_this->sampleRateIndex, _this->sampleRateListString.c_str())) {
            if (validDeviceOpen) {
                _this->sampleRate = _this->sampleRates[_this->sampleRateIndex];
                _this->applySampleRate();
                // Auto follows the sample rate, and on B2xx a new sample rate can change the
                // master clock rate, which resets the analog bandwidth
                _this->applyBandwidth();
                _this->saveSetting(SAMPLE_RATE_FIELD, _this->sampleRate);
            }
        }

        ImGui::LeftLabel("Bandwidth");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::Combo(CONCAT("##uhd_bandwidth_", deviceName), &_this->bandwidthIndex, _this->bandwidthListString.c_str())) {
            if (validDeviceOpen) {
                // index 0 is Auto
                _this->bandwidth = (_this->bandwidthIndex > 0) ? _this->bandwidths[_this->bandwidthIndex - 1] : 0.0;
                _this->applyBandwidth();
                _this->saveSetting(BANDWIDTH_FIELD, _this->bandwidth);
            }
        }
        // checked directly, a master clock rate change above closes the device for a reopen
        if (_this->uhdDevice && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Analog filter in front of the ADC, currently %s.\n"
                              "Auto passes the sample rate plus twice the LO offset.\n"
                              "Narrower cuts the spectrum edges, wider lets more strong out-of-band signals reach the ADC.",
                              formatRate(_this->uhdDevice->getRxBandwidth()).c_str());
        }

        ImGui::LeftLabel("Antenna");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::Combo(CONCAT("##uhd_antenna_", deviceName), &_this->rxAntennaIndex, _this->antennaListString.c_str())) {
            if (validDeviceOpen) {
                _this->uhdDevice->setRxAntennaByIndex(_this->rxAntennaIndex);
                _this->saveSetting(ANTENNA_INDEX_FIELD, _this->rxAntennaIndex);
            }
        }

        int rxGainMin = _this->uhdDevice ? _this->uhdDevice->getRxGainMin() : 0;
        int rxGainMax = _this->uhdDevice ? _this->uhdDevice->getRxGainMax() : 0;
        std::string gainLabel{ "Rx Gain" };
        if (_this->agc) { style::beginDisabled(); }
        ImGui::PushItemWidth(menuWidth - ImGui::CalcTextSize(gainLabel.c_str()).x - 10);
        ImGui::LeftLabel(gainLabel.c_str());
        if (ImGui::SliderInt(CONCAT("##uhd_rx_gain_", deviceName), &_this->rxGain, rxGainMin, rxGainMax, "%d dB")) {
            if (validDeviceOpen) {
                _this->uhdDevice->setRxGain(_this->rxGain);
                _this->saveSetting(RX_GAIN_FIELD, _this->rxGain);
            }
        }
        ImGui::PopItemWidth();
        if (_this->agc) { style::endDisabled(); }

        if (ImGui::Checkbox(CONCAT("AGC##uhd_agc_", deviceName), &_this->agc)) {
            if (validDeviceOpen) {
                _this->uhdDevice->setRxAgc(_this->agc);
                if (!_this->agc) {
                    _this->uhdDevice->setRxGain(_this->rxGain);
                }
                _this->saveSetting(AGC_FIELD, _this->agc);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Automatic gain control in the RF frontend.\nSupported by AD936x based devices (B2xx, E3xx).");
        }

        if (ImGui::Checkbox(CONCAT("DC offset correction##uhd_dc_offset_", deviceName), &_this->dcOffsetAuto)) {
            if (validDeviceOpen) {
                _this->uhdDevice->setRxDcOffsetAuto(_this->dcOffsetAuto);
                _this->saveSetting(DC_OFFSET_AUTO_FIELD, _this->dcOffsetAuto);
            }
        }
        if (ImGui::Checkbox(CONCAT("IQ balance correction##uhd_iq_balance_", deviceName), &_this->iqBalanceAuto)) {
            if (validDeviceOpen) {
                _this->uhdDevice->setRxIqBalanceAuto(_this->iqBalanceAuto);
                _this->saveSetting(IQ_BALANCE_AUTO_FIELD, _this->iqBalanceAuto);
            }
        }

        ImGui::LeftLabel("LO offset (kHz)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        double loOffsetKHz = _this->loOffset / 1e3;
        if (ImGui::InputDouble(CONCAT("##uhd_lo_offset_", deviceName), &loOffsetKHz, 0.0, 0.0, "%.3f", ImGuiInputTextFlags_EnterReturnsTrue)) {
            _this->loOffset = loOffsetKHz * 1e3;
            if (validDeviceOpen) {
                _this->applyBandwidth(); // Auto covers the offset
                _this->uhdDevice->setLoOffset(_this->loOffset);
                _this->saveSetting(LO_OFFSET_FIELD, _this->loOffset);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Tunes the analog LO away from the center frequency and lets the FPGA shift the signal back.\n"
                              "Moves the DC spike and LO leakage out of the spectrum when larger than half the sample rate.\n"
                              "Auto bandwidth covers the offset, a fixed bandwidth has to be wide enough.\n"
                              "0 disables it. Confirm with Enter.");
        }

        if (ImGui::Checkbox(CONCAT("Integer-N tuning##uhd_integer_n_", deviceName), &_this->integerN)) {
            if (validDeviceOpen) {
                _this->uhdDevice->setIntegerN(_this->integerN);
                _this->saveSetting(INTEGER_N_FIELD, _this->integerN);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Lower phase noise and spurs, but coarser LO steps which the FPGA compensates.\n"
                              "Only supported by some daughterboards (e.g. SBX, UBX, WBX, CBX), ignored otherwise.");
        }

        if (!validDeviceOpen) { style::endDisabled(); }
    }

    static void selectHandler(void* ctx) {
        flog::debug("UHDSourceModule::selectHandler");
        UHDSourceModule* _this = (UHDSourceModule*)ctx;
    }

    static void deselectHandler(void* ctx) {
        flog::debug("UHDSourceModule::deselectHandler");
        UHDSourceModule* _this = (UHDSourceModule*)ctx;
    }

    static void startHandler(void* ctx) {
        flog::debug("UHDSourceModule::startHandler");
        UHDSourceModule* _this = (UHDSourceModule*)ctx;
        _this->pollTask();
        _this->running = true;
        // while a device is still opening, it starts receiving once it is open
        _this->startReceiving();
    }

    static void stopHandler(void* ctx) {
        flog::debug("UHDSourceModule::stopHandler");
        UHDSourceModule* _this = (UHDSourceModule*)ctx;
        if (_this->uhdDevice) {
            flog::debug("stop receiving data");
            _this->uhdDevice->stopReceiving();
        }
        _this->running = false;
        _this->receiving = false;
    }

    static void tuneHandler(double freq, void* ctx) {
        flog::debug("UHDSourceModule::tuneHandler: freq = {0}", freq);
        UHDSourceModule* _this = (UHDSourceModule*)ctx;
        // remembered so that a device opened later is tuned as well
        _this->frequency = freq;
        _this->pollTask();
        if (_this->uhdDevice) {
            _this->uhdDevice->setCenterFrequency(freq);
        }
    }

    // helpers
    void startReceiving() {
        if (running && !receiving && uhdDevice) {
            uhdDevice->startReceiving(stream);
            receiving = true;
        }
    }

    // Opens the selected device in the background. Opening can take several seconds,
    // e.g. a B2xx gets its FPGA image (and after attaching also its firmware) uploaded.
    static void openUHDDevice(void* ctx) {
        UHDSourceModule* _this = (UHDSourceModule*)ctx;
        // release the previous device first, a reopen of the same device would fail otherwise
        _this->uhdDevice = nullptr;
        _this->receiving = false;
        _this->clearLists();
        _this->openError.clear();

        if (_this->devices.empty() || (_this->deviceIndex < 1)) {
            flog::info("select a valid device, not doing anything");
            return;
        }

        const Device device = _this->devices.at(_this->deviceIndex);
        // the master clock rate is a device argument
        _this->loadSettings(device.serial());
        const double masterClockRate = _this->masterClockRate;

        flog::info("opening device with serial {0}", device.serial());
        _this->runInBackground(BackgroundTask::Kind::Open, [device, masterClockRate](BackgroundTask& task) {
            auto uhdDevice = std::make_unique<UHDDevice>(device);
            try {
                uhdDevice->open(masterClockRate);
                if (uhdDevice->isOpen()) {
                    task.device = std::move(uhdDevice);
                }
                else {
                    task.error = "the device could not be created";
                }
            }
            catch (const std::exception& e) {
                task.error = e.what();
            }
        });
    }

    // Configures the device opened in the background, runs on the UI thread
    void finishOpen(BackgroundTask& task) {
        const std::string serial = devices.at(deviceIndex).serial();
        if (!task.device) {
            flog::error("could not open device with serial {0}: {1}", serial, task.error);
            openError = "Could not open device: " + task.error;
            return;
        }
        uhdDevice = std::move(task.device);
        // the menu shows defaults while no device is open
        loadSettings(serial);

        // the channel has to be selected first, the other settings apply to it
        rxChannelIndex = std::clamp<int>(rxChannelIndex, 0, std::max<int>(0, uhdDevice->getRxChannelCount() - 1));
        uhdDevice->setChannelIndex(rxChannelIndex);

        // these are per device, applied only once and only if configured, the device default is used otherwise
        if (!clockSource.empty()) {
            uhdDevice->setClockSource(clockSource);
        }
        if (!timeSource.empty()) {
            uhdDevice->setTimeSource(timeSource);
        }
        uhdDevice->setOtwFormat(otwFormat);
        uhdDevice->setLoOffset(loOffset);
        uhdDevice->setIntegerN(integerN);

        updateLists();
        applySettings();
        pollSensors(true);
        flog::debug("device opened: index = {0}, serial = {1}", deviceIndex, serial);

        startReceiving();
    }

    // Reads the stored settings of a device, missing ones get defaults.
    void loadSettings(const std::string& serial) {
        resetSettings();

        config.acquire();
        const nlohmann::json deviceConfig = config.conf[DEVICES_FIELD].contains(serial) ? config.conf[DEVICES_FIELD][serial] : nlohmann::json::object();
        config.release();

        try {
            rxChannelIndex = deviceConfig.value(CHANNEL_INDEX_FIELD, rxChannelIndex);
            rxAntennaIndex = deviceConfig.value(ANTENNA_INDEX_FIELD, rxAntennaIndex);
            rxGain = deviceConfig.value(RX_GAIN_FIELD, rxGain);
            masterClockRate = deviceConfig.value(MASTER_CLOCK_RATE_FIELD, masterClockRate);
            clockSource = deviceConfig.value(CLOCK_SOURCE_FIELD, clockSource);
            timeSource = deviceConfig.value(TIME_SOURCE_FIELD, timeSource);
            otwFormat = deviceConfig.value(OTW_FORMAT_FIELD, otwFormat);
            loOffset = deviceConfig.value(LO_OFFSET_FIELD, loOffset);
            integerN = deviceConfig.value(INTEGER_N_FIELD, integerN);
            agc = deviceConfig.value(AGC_FIELD, agc);
            dcOffsetAuto = deviceConfig.value(DC_OFFSET_AUTO_FIELD, dcOffsetAuto);
            iqBalanceAuto = deviceConfig.value(IQ_BALANCE_AUTO_FIELD, iqBalanceAuto);
            agcConfigured = deviceConfig.contains(AGC_FIELD);
            dcOffsetAutoConfigured = deviceConfig.contains(DC_OFFSET_AUTO_FIELD);
            iqBalanceAutoConfigured = deviceConfig.contains(IQ_BALANCE_AUTO_FIELD);

            // older versions stored indices into a list of 1 MHz steps starting at 1 MHz
            if (deviceConfig.contains(SAMPLE_RATE_FIELD)) {
                sampleRate = deviceConfig[SAMPLE_RATE_FIELD];
            }
            else if (deviceConfig.contains(LEGACY_SAMPLE_RATE_INDEX_FIELD)) {
                sampleRate = (deviceConfig[LEGACY_SAMPLE_RATE_INDEX_FIELD].get<int>() + 1) * 1e6;
            }
            if (deviceConfig.contains(BANDWIDTH_FIELD)) {
                bandwidth = deviceConfig[BANDWIDTH_FIELD];
            }
            else if (deviceConfig.contains(LEGACY_BANDWIDTH_INDEX_FIELD)) {
                bandwidth = (deviceConfig[LEGACY_BANDWIDTH_INDEX_FIELD].get<int>() + 1) * 1e6;
            }
        }
        catch (const std::exception& e) {
            flog::error("invalid settings for device {0}, using defaults: {1}", serial, e.what());
            resetSettings();
        }

        otwFormatIndex = 0;
        for (int i = 0; i < static_cast<int>(OTW_FORMATS.size()); ++i) {
            if (otwFormat == OTW_FORMATS[i].value) { otwFormatIndex = i; }
        }
        otwFormat = OTW_FORMATS[otwFormatIndex].value;
    }

    void resetSettings() {
        rxChannelIndex = 0;
        rxAntennaIndex = 0;
        rxGain = 0;
        sampleRate = DEFAULT_SAMPLE_RATE;
        bandwidth = 0.0;
        masterClockRate = 0.0;
        clockSource.clear();
        timeSource.clear();
        otwFormat = UHDDevice::DEFAULT_OTW_FORMAT;
        loOffset = 0.0;
        integerN = false;
        agc = false;
        dcOffsetAuto = true;
        iqBalanceAuto = true;
        agcConfigured = false;
        dcOffsetAutoConfigured = false;
        iqBalanceAutoConfigured = false;
        sampleRateIndex = 0;
        bandwidthIndex = 0;
        masterClockRateIndex = 0;
        clockSourceIndex = 0;
        timeSourceIndex = 0;
        otwFormatIndex = 0;
        refLocked.reset();
        gpsLocked.reset();
    }

    // Applies the settings which belong to the selected channel
    void applySettings() {
        if (!uhdDevice) { return; }

        applySampleRate();

        bandwidthIndex = 0;
        if ((bandwidth > 0.0) && !bandwidths.empty()) {
            const int index = closestIndex(bandwidths, bandwidth);
            bandwidth = bandwidths[index];
            bandwidthIndex = index + 1;
        }
        applyBandwidth();

        rxAntennaIndex = std::clamp<int>(rxAntennaIndex, 0, std::max<int>(0, uhdDevice->getAntennas().size() - 1));
        uhdDevice->setRxAntennaByIndex(rxAntennaIndex);

        // only sent when changed by the user once, devices without support would warn on every open
        if (dcOffsetAutoConfigured) {
            uhdDevice->setRxDcOffsetAuto(dcOffsetAuto);
        }
        if (iqBalanceAutoConfigured) {
            uhdDevice->setRxIqBalanceAuto(iqBalanceAuto);
        }
        if (agcConfigured) {
            uhdDevice->setRxAgc(agc);
        }

        rxGain = std::clamp<int>(rxGain, uhdDevice->getRxGainMin(), uhdDevice->getRxGainMax());
        if (!agc) {
            uhdDevice->setRxGain(rxGain);
        }

        if (frequency > 0.0) {
            uhdDevice->setCenterFrequency(frequency);
        }
    }

    // Auto: the analog filter passes exactly what the DDC keeps, i.e. the sample rate
    // around the LO offset. Wider would only let more out-of-band signals reach the ADC.
    double autoBandwidth() const {
        const double rate = uhdDevice ? uhdDevice->getRxSampleRate() : 0.0;
        return rate + 2.0 * std::abs(loOffset);
    }

    void applyBandwidth() {
        if (!uhdDevice || bandwidths.empty()) { return; }
        uhdDevice->setRxBandwidth((bandwidth > 0.0) ? bandwidth : autoBandwidth());
    }

    void applySampleRate() {
        if (!uhdDevice || sampleRates.empty()) { return; }
        sampleRateIndex = closestIndex(sampleRates, sampleRate);
        uhdDevice->setRxSampleRate(sampleRates[sampleRateIndex]);
        core::setInputSampleRate(uhdDevice->getRxSampleRate());
    }

    // Rebuilds the option lists, which depend on the device and the selected channel
    void updateLists() {
        clearLists();
        if (!uhdDevice) { return; }

        std::vector<int> channelIndices(uhdDevice->getRxChannelCount());
        for (int i = 0; i < static_cast<int>(channelIndices.size()); ++i) {
            channelIndices[i] = i;
        }
        channelListString = toComboString(channelIndices, [](int i) { return std::to_string(i); });

        sampleRates = uhdDevice->getRxSampleRates();
        sampleRateListString = toComboString(sampleRates, formatRate);

        bandwidths = uhdDevice->getRxBandwidths();
        bandwidthListString = bandwidths.empty() ? std::string() : std::string("Auto") + '\0' + toComboString(bandwidths, formatRate);

        antennaListString = toComboString(uhdDevice->getAntennas(), [](const std::string& s) { return s; });

        masterClockRates = uhdDevice->getMasterClockRates();
        masterClockRateListString = std::string("Default") + '\0' + toComboString(masterClockRates, formatRate);
        masterClockRateIndex = 0;
        if (masterClockRate > 0.0 && !masterClockRates.empty()) {
            const int index = closestIndex(masterClockRates, masterClockRate);
            if (std::abs(masterClockRates[index] - masterClockRate) < 1.0) {
                masterClockRateIndex = index + 1;
            }
        }

        clockSources = uhdDevice->getClockSources();
        clockSourceListString = toComboString(clockSources, [](const std::string& s) { return s; });
        clockSourceIndex = std::max(0, indexOf(clockSources, uhdDevice->getClockSource()));

        timeSources = uhdDevice->getTimeSources();
        timeSourceListString = toComboString(timeSources, [](const std::string& s) { return s; });
        timeSourceIndex = std::max(0, indexOf(timeSources, uhdDevice->getTimeSource()));
    }

    void clearLists() {
        channelListString.clear();
        sampleRates.clear();
        sampleRateListString.clear();
        bandwidths.clear();
        bandwidthListString.clear();
        antennaListString.clear();
        masterClockRates.clear();
        masterClockRateListString.clear();
        clockSources.clear();
        clockSourceListString.clear();
        timeSources.clear();
        timeSourceListString.clear();
        otwFormatListString = toComboString(OTW_FORMATS, [](const OtwFormat& f) { return std::string(f.label); });
    }

    // Reads lock sensors, at most once per second unless forced, as it talks to the device.
    void pollSensors(bool force) {
        if (!uhdDevice) { return; }
        const auto now = std::chrono::steady_clock::now();
        if (!force && (now - lastSensorPoll < std::chrono::seconds(1))) { return; }
        lastSensorPoll = now;

        // with the internal reference, the lock state says nothing
        const bool externalReference = !clockSources.empty() && (clockSources[clockSourceIndex] != "internal");
        refLocked = externalReference ? uhdDevice->readMboardSensorBool("ref_locked") : std::nullopt;
        gpsLocked = uhdDevice->readMboardSensorBool("gps_locked");
    }

    void drawSensorStatus() const {
        const ImVec4 green(0.0f, 1.0f, 0.0f, 1.0f);
        const ImVec4 red(1.0f, 0.0f, 0.0f, 1.0f);
        if (refLocked.has_value()) {
            ImGui::TextUnformatted("Reference:");
            ImGui::SameLine();
            ImGui::TextColored(*refLocked ? green : red, *refLocked ? "Locked" : "Not locked");
        }
        if (gpsLocked.has_value()) {
            ImGui::TextUnformatted("GPS:");
            ImGui::SameLine();
            ImGui::TextColored(*gpsLocked ? green : red, *gpsLocked ? "Locked" : "Not locked");
        }
    }

    template <typename T>
    void saveSetting(const std::string& key, const T& value) {
        if (!uhdDevice) { return; }
        config.acquire();
        config.conf[DEVICES_FIELD][uhdDevice->serial()][key] = value;
        config.release(true);
        if (key == AGC_FIELD) { agcConfigured = true; }
        if (key == DC_OFFSET_AUTO_FIELD) { dcOffsetAutoConfigured = true; }
        if (key == IQ_BALANCE_AUTO_FIELD) { iqBalanceAutoConfigured = true; }
    }

    static uhd::device_addrs_t queryUHDDevices() {
        try {
            return uhd::device::find(append_findall(uhd::device_addr_t("")));
        }
        catch (const std::exception& e) {
            flog::error("UHD device discovery failed: {0}", e.what());
            return {};
        }
    }

    // The thread is detached and only owns the shared state, because a stuck USB
    // transfer inside UHD can't be interrupted and must not block shutdown.
    // A device opened after the module is gone is closed by the thread.
    template <typename Work>
    void runInBackground(BackgroundTask::Kind kind, Work work) {
        auto state = std::make_shared<BackgroundTask>(kind);
        task = state;
        setUhdStatus("");
        std::thread([state, work = std::move(work)]() {
            work(*state);
            std::lock_guard<std::mutex> lock(state->mutex);
            state->done = true;
        }).detach();
    }

    // Takes over the result of a finished background task. Called from the UI handlers.
    void pollTask() {
        if (!task) { return; }
        {
            std::lock_guard<std::mutex> lock(task->mutex);
            if (!task->done) { return; }
        }
        const std::shared_ptr<BackgroundTask> finished = std::move(task); // leaves task empty

        switch (finished->kind) {
        case BackgroundTask::Kind::InitialDiscovery:
            finishInitialDiscovery(finished->addrs);
            break;
        case BackgroundTask::Kind::Refresh: {
            const std::string selected = devices.at(deviceIndex).serial();
            setDevices(finished->addrs);
            // if new devices are found, the order could change
            deviceIndex = devices.getDeviceIndexBySerial(selected);
            break;
        }
        case BackgroundTask::Kind::Open:
            finishOpen(*finished);
            break;
        }
    }

    void finishInitialDiscovery(const uhd::device_addrs_t& addrs) {
        setDevices(addrs);

        config.acquire();
        const std::string lastUsedDevice = config.conf[DEVICE_FIELD];
        config.release();

        const Device& device = devices.getDeviceBySerial(lastUsedDevice);
        if (device.isValid()) {
            flog::debug("device {0} is valid", device.serial());
            deviceIndex = devices.getDeviceIndexBySerial(device.serial());
            openUHDDevice(this);
        }
        else {
            flog::debug("device {0} is not valid", device.serial());
            config.acquire();
            config.conf[DEVICE_FIELD] = "";
            config.release(true);
        }
    }

    void drawBusyStatus() {
        const char spinner = "|/-\\"[static_cast<int>(ImGui::GetTime() / 0.15) & 3];
        if (task->kind == BackgroundTask::Kind::Open) {
            ImGui::Text("%c Opening %s...", spinner, devices.at(deviceIndex).product().c_str());
        }
        else {
            ImGui::Text("%c Searching for devices...", spinner);
        }
        const std::string status = getUhdStatus();
        if (!status.empty()) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", status.c_str());
            ImGui::PopTextWrapPos();
        }
    }

    void setDevices(const uhd::device_addrs_t& device_addrs) {
        devices.clear();
        if (device_addrs.empty()) {
            flog::info("No UHD Devices Found");
        }

        for (const auto& device_addr : device_addrs) {
            const int index = devices.add(Device{});
            Device& device = devices.at(index);
            device.name(device_addr[Device::NAME_FIELD]);
            device.product(device_addr[Device::PRODUCT_FIELD]);
            device.serial(device_addr[Device::SERIAL_FIELD]);
            device.type(device_addr[Device::TYPE_FIELD]);
            flog::debug("Device");
            flog::debug("    Serial: {0}", device.serial());
            flog::debug("    Product: {0}", device.product());
            flog::debug("    Name: {0}", device.name());
            flog::debug("    Type: {0}", device.type());
        }

        if (!devices.empty()) {
            devices.sortBySerial();
            flog::info("found {0} device(s)", devices.size());
        }
    }

    std::string getDeviceListString() const {
        std::stringstream deviceList;
        for (const auto& device : devices) {
            if (device.serial().empty()) {
                deviceList << device.product();
            }
            else {
                deviceList << device.product() << " (" << device.serial() << ")";
            }
            deviceList.write("\0", 1);
        }
        return deviceList.str();
    }

    static constexpr double DEFAULT_SAMPLE_RATE = 1e6;

    bool enabled = false;
    bool running = false;   // started by SDR++, a device opened later starts receiving right away
    bool receiving = false; // the open device is streaming
    int deviceIndex = 0; // currently selected device index
    double frequency = 0.0; // last requested center frequency [Hz], 0 if not tuned yet

    // settings of the open device
    int rxGain = 0;
    int rxChannelIndex = 0;
    int rxAntennaIndex = 0;
    double sampleRate = DEFAULT_SAMPLE_RATE; // [Sps]
    double bandwidth = 0.0;                   // [Hz], 0: Auto
    double masterClockRate = 0.0;             // [Hz], 0: device default
    std::string clockSource;                  // empty: device default
    std::string timeSource;                   // empty: device default
    std::string otwFormat = UHDDevice::DEFAULT_OTW_FORMAT;
    double loOffset = 0.0; // [Hz]
    bool integerN = false;
    bool agc = false;
    bool dcOffsetAuto = true;
    bool iqBalanceAuto = true;
    bool agcConfigured = false;
    bool dcOffsetAutoConfigured = false;
    bool iqBalanceAutoConfigured = false;

    // option lists and the selected entries
    int sampleRateIndex = 0;
    int bandwidthIndex = 0;       // 0: Auto, otherwise bandwidths[index - 1]
    int masterClockRateIndex = 0; // 0: default, otherwise masterClockRates[index - 1]
    int clockSourceIndex = 0;
    int timeSourceIndex = 0;
    int otwFormatIndex = 0;
    std::vector<double> sampleRates;
    std::vector<double> bandwidths;
    std::vector<double> masterClockRates;
    std::vector<std::string> clockSources;
    std::vector<std::string> timeSources;
    std::string channelListString;
    std::string sampleRateListString;
    std::string bandwidthListString;
    std::string antennaListString;
    std::string masterClockRateListString;
    std::string clockSourceListString;
    std::string timeSourceListString;
    std::string otwFormatListString = toComboString(OTW_FORMATS, [](const OtwFormat& f) { return std::string(f.label); });

    // sensor state, empty if not available
    std::optional<bool> refLocked;
    std::optional<bool> gpsLocked;
    std::chrono::steady_clock::time_point lastSensorPoll;

    std::string name;
    std::unique_ptr<UHDDevice> uhdDevice;
    dsp::stream<dsp::complex_t> stream;
    SourceManager::SourceHandler sourceHandler;
    Devices devices;
    std::shared_ptr<BackgroundTask> task; // set while a device search or open is running
    std::string openError;                // reason of the last failed open, shown in the menu

    static const std::string ANTENNA_INDEX_FIELD;
    static const std::string RX_GAIN_FIELD;
    static const std::string SAMPLE_RATE_FIELD;
    static const std::string BANDWIDTH_FIELD;
    static const std::string LEGACY_SAMPLE_RATE_INDEX_FIELD;
    static const std::string LEGACY_BANDWIDTH_INDEX_FIELD;
    static const std::string CHANNEL_INDEX_FIELD;
    static const std::string MASTER_CLOCK_RATE_FIELD;
    static const std::string CLOCK_SOURCE_FIELD;
    static const std::string TIME_SOURCE_FIELD;
    static const std::string OTW_FORMAT_FIELD;
    static const std::string LO_OFFSET_FIELD;
    static const std::string INTEGER_N_FIELD;
    static const std::string AGC_FIELD;
    static const std::string DC_OFFSET_AUTO_FIELD;
    static const std::string IQ_BALANCE_AUTO_FIELD;
};

const std::string UHDSourceModule::DEVICE_FIELD = "device";
const std::string UHDSourceModule::DEVICES_FIELD = "devices";
const std::string UHDSourceModule::ANTENNA_INDEX_FIELD = "antennaIndex";
const std::string UHDSourceModule::RX_GAIN_FIELD = "rxGain";
const std::string UHDSourceModule::SAMPLE_RATE_FIELD = "sampleRate";
const std::string UHDSourceModule::BANDWIDTH_FIELD = "bandwidth";
const std::string UHDSourceModule::LEGACY_SAMPLE_RATE_INDEX_FIELD = "sampleRateIndex";
const std::string UHDSourceModule::LEGACY_BANDWIDTH_INDEX_FIELD = "bandwidthIndex";
const std::string UHDSourceModule::CHANNEL_INDEX_FIELD = "channel";
const std::string UHDSourceModule::MASTER_CLOCK_RATE_FIELD = "masterClockRate";
const std::string UHDSourceModule::CLOCK_SOURCE_FIELD = "clockSource";
const std::string UHDSourceModule::TIME_SOURCE_FIELD = "timeSource";
const std::string UHDSourceModule::OTW_FORMAT_FIELD = "otwFormat";
const std::string UHDSourceModule::LO_OFFSET_FIELD = "loOffset";
const std::string UHDSourceModule::INTEGER_N_FIELD = "integerN";
const std::string UHDSourceModule::AGC_FIELD = "agc";
const std::string UHDSourceModule::DC_OFFSET_AUTO_FIELD = "dcOffsetAuto";
const std::string UHDSourceModule::IQ_BALANCE_AUTO_FIELD = "iqBalanceAuto";

MOD_EXPORT void _INIT_() {
    forwardUhdLogs();

    json def = json({});
    def[UHDSourceModule::DEVICE_FIELD] = "";
    def[UHDSourceModule::DEVICES_FIELD] = json({});
    config.setPath(core::args["root"].s() + "/uhd_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new UHDSourceModule(std::move(name));
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (UHDSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
