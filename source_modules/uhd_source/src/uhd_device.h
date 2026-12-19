#pragma once

#include "device.h"

#include "dsp/stream.h"
#include "dsp/types.h"

#include <uhd/property_tree.hpp>
#include <uhd/types/tune_request.hpp>
#include <uhd/usrp/multi_usrp.hpp>

#include <utils/flog.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class UHDDevice {
public:
    static constexpr const char* DEFAULT_OTW_FORMAT = "sc16";

    UHDDevice(Device device) : device(std::move(device)) {
    }

    ~UHDDevice() {
        stopReceiving();
    }

    // masterClockRate: 0 lets the device choose (B2xx then adapts it to the sample rate)
    void open(double masterClockRate = 0.0) {
        if (!device.isValid()) {
            flog::warn("UHD: tried to open invalid device with serial {0}", device.serial());
            return;
        }

        uhd::device_addr_t args(device.toUhdArgs());
        if (masterClockRate > 0.0) {
            args["master_clock_rate"] = std::to_string(masterClockRate);
        }

        usrp = uhd::usrp::multi_usrp::make(args);
        if (!usrp) {
            flog::error("UHD: could not make UHD device with serial {0}", device.serial());
            return;
        }

        const size_t rxChannelCount = getRxChannelCount();
        flog::debug("UHD: device has {0} rx channels", std::to_string(rxChannelCount));

        channels.clear();
        channels.reserve(rxChannelCount);
        for (size_t channelIndex = 0; channelIndex < rxChannelCount; ++channelIndex) {
            ChannelInfo info;
            info.bandwidthRange = usrp->get_rx_bandwidth_range(channelIndex);
            info.frequencyRange = usrp->get_rx_freq_range(channelIndex);
            info.gainRange = usrp->get_rx_gain_range(channelIndex);
            info.antennas = usrp->get_rx_antennas(channelIndex);
            flog::info("UHD: channel {0}", std::to_string(channelIndex));
            flog::info("    bandwidth range from {0} to {1}", info.bandwidthRange.start(), info.bandwidthRange.stop());
            flog::info("    frequency range from {0} to {1}", info.frequencyRange.start(), info.frequencyRange.stop());
            flog::info("    gain range from {0} to {1}", info.gainRange.start(), info.gainRange.stop());
            flog::info("    available antennas {0}", std::to_string(info.antennas.size()));
            for (const auto& antenna : info.antennas) {
                flog::info("        {0}", antenna);
            }
            channels.push_back(std::move(info));
        }

        // not every device implements these, an empty list hides the setting
        clockSources = queryList("clock sources", [this]() { return usrp->get_clock_sources(0); });
        timeSources = queryList("time sources", [this]() { return usrp->get_time_sources(0); });
        mboardSensors = queryList("motherboard sensors", [this]() { return usrp->get_mboard_sensor_names(0); });
        try {
            masterClockRateRange = usrp->get_master_clock_rate_range(0);
        }
        catch (const std::exception& e) {
            flog::debug("UHD: could not query master clock rate range: {0}", e.what());
            masterClockRateRange = uhd::meta_range_t();
        }
        autoMasterClockRate = queryAutoMasterClockRate();

        flog::info("UHD: master clock rate is {0} Hz{1}", getMasterClockRate(), autoMasterClockRate ? " (auto)" : "");
        flog::info("UHD: rx rate is {0} Sps", usrp->get_rx_rate(currentChannelIndex));
        flog::info("UHD: rx frequency is {0} Hz", usrp->get_rx_freq(currentChannelIndex));
        flog::info("UHD: rx bandwidth is {0} Hz", usrp->get_rx_bandwidth(currentChannelIndex));
        flog::info("UHD: rx gain is {0} dB", usrp->get_rx_gain(currentChannelIndex));
    }

    bool isOpen() const {
        return usrp ? true : false;
    }

    void startReceiving(dsp::stream<dsp::complex_t>& stream) {
        receiving = true;
        activeStream = &stream;
        receivingThread = std::thread(&UHDDevice::worker, this, std::ref(stream));
    }

    void stopReceiving() {
        receiving = false;
        // the worker may wait in swap() for a reader which doesn't read anymore
        if (activeStream) { activeStream->stopWriter(); }
        if (receivingThread.joinable()) {
            receivingThread.join();
        }
        if (activeStream) { activeStream->clearWriteStop(); }
        activeStream = nullptr;
    }

    void close() {
        stopReceiving();
    }

    std::string serial() const {
        return device.serial();
    }

    // Only takes effect for the next startReceiving(), the stream is bound to the channel.
    void setChannelIndex(const size_t channel_index) { // [0..N-1]
        if (!usrp) { return; }
        const size_t rxChannels = getRxChannelCount();
        if (channel_index < rxChannels) {
            currentChannelIndex = channel_index;
        }
        else {
            flog::error("UHD: channel index {0} is not between 0 and {1}", std::to_string(channel_index), std::to_string(rxChannels - 1));
        }
    }

    void setCenterFrequency(double center_frequency) { // [Hz]
        if (!usrp) { return; }
        centerFrequency = std::clamp(center_frequency, getRxFrequencyMin(), getRxFrequencyMax());

        // With an LO offset, the analog LO is placed next to the wanted frequency and
        // the DSP shifts the signal back, which moves the DC spike out of the spectrum.
        uhd::tune_request_t tuneRequest = (loOffset != 0.0) ? uhd::tune_request_t(centerFrequency, loOffset)
                                                            : uhd::tune_request_t(centerFrequency);
        if (integerN) {
            tuneRequest.args = uhd::device_addr_t("mode_n=integer");
        }
        flog::debug("UHD: set rx center frequency to {0} Hz (lo offset {1} Hz)", centerFrequency, loOffset);
        tryUhd("tune", [&]() {
            uhd::tune_result_t result = usrp->set_rx_freq(tuneRequest, currentChannelIndex);
            flog::debug("UHD: tune result of setCenterFrequency: {0}", result.to_pp_string());
        });
    }

    void setLoOffset(double offset) { // [Hz]
        loOffset = offset;
        retune();
    }

    void setIntegerN(bool enabled) {
        integerN = enabled;
        retune();
    }

    void setRxBandwidth(double bandwidth) { // [Hz]
        if (!usrp) { return; }
        bandwidth = std::clamp(bandwidth, getRxBandwidthMin(), getRxBandwidthMax());
        flog::debug("UHD: set rx bandwidth to {0} Hz", bandwidth);
        tryUhd("set rx bandwidth", [&]() {
            usrp->set_rx_bandwidth(bandwidth, currentChannelIndex);
            flog::debug("UHD: actual bandwidth is {0} Hz", usrp->get_rx_bandwidth(currentChannelIndex));
        });
    }

    void setRxGain(double gain) { // [dB]
        if (!usrp) { return; }
        gain = std::clamp(gain, getRxGainMin(), getRxGainMax());
        flog::debug("UHD: set rx gain to {0} dB", gain);
        tryUhd("set rx gain", [&]() { usrp->set_rx_gain(gain, currentChannelIndex); });
    }

    void setRxSampleRate(double sampleRate) { // [Sps]
        if (!usrp) { return; }
        flog::debug("UHD: set rx sample rate to {0} Sps", sampleRate);
        tryUhd("set rx sample rate", [&]() {
            usrp->set_rx_rate(sampleRate, currentChannelIndex);
            flog::debug("UHD: actual rx sample rate is {0} Sps, master clock rate is {1} Hz", usrp->get_rx_rate(currentChannelIndex), usrp->get_master_clock_rate(0));
        });
    }

    void setRxAntenna(const std::string& antenna) {
        if (!usrp) { return; }
        const std::vector<std::string>& antennas = getAntennas();
        if (std::find(antennas.begin(), antennas.end(), antenna) != antennas.end()) {
            flog::debug("UHD: set rx antenna to {0}", antenna);
            tryUhd("set rx antenna", [&]() { usrp->set_rx_antenna(antenna, currentChannelIndex); });
        }
    }

    void setRxAntennaByIndex(const int antennaIndex) {
        const std::vector<std::string>& antennas = getAntennas();
        if (usrp && (antennaIndex >= 0) && (antennaIndex < antennas.size())) {
            setRxAntenna(antennas[antennaIndex]);
        }
    }

    // UHD logs a warning if the device doesn't support AGC, DC offset or IQ balance correction
    void setRxAgc(bool enabled) {
        if (!usrp) { return; }
        flog::debug("UHD: set rx agc to {0}", enabled);
        tryUhd("set rx agc", [&]() { usrp->set_rx_agc(enabled, currentChannelIndex); });
    }

    void setRxDcOffsetAuto(bool enabled) {
        if (!usrp) { return; }
        flog::debug("UHD: set automatic rx dc offset correction to {0}", enabled);
        tryUhd("set rx dc offset correction", [&]() { usrp->set_rx_dc_offset(enabled, currentChannelIndex); });
    }

    void setRxIqBalanceAuto(bool enabled) {
        if (!usrp) { return; }
        flog::debug("UHD: set automatic rx iq balance correction to {0}", enabled);
        tryUhd("set rx iq balance correction", [&]() { usrp->set_rx_iq_balance(enabled, currentChannelIndex); });
    }

    void setClockSource(const std::string& source) {
        if (!usrp || !contains(clockSources, source)) { return; }
        flog::debug("UHD: set clock source to {0}", source);
        tryUhd("set clock source", [&]() { usrp->set_clock_source(source, 0); });
        // the LO relocks to the new reference
        retune();
    }

    void setTimeSource(const std::string& source) {
        if (!usrp || !contains(timeSources, source)) { return; }
        flog::debug("UHD: set time source to {0}", source);
        tryUhd("set time source", [&]() { usrp->set_time_source(source, 0); });
    }

    // Wire format between device and host, takes effect for the next startReceiving()
    void setOtwFormat(const std::string& format) {
        otwFormat = format;
    }

    size_t getRxChannelCount() const { // [0..N-1]
        if (usrp) {
            return usrp->get_rx_num_channels();
        }
        return 0;
    }

    size_t getChannelIndex() const { // [0..N-1]
        return currentChannelIndex;
    }

    double getCenterFrequency() const { // [Hz]
        if (usrp) {
            return usrp->get_rx_freq(currentChannelIndex);
        }
        return 0.0;
    }

    double getRxBandwidth() const { // [Hz]
        if (usrp) {
            return usrp->get_rx_bandwidth(currentChannelIndex);
        }
        return 0.0;
    }

    double getRxGain() const { // [dB]
        if (usrp) {
            return usrp->get_rx_gain(currentChannelIndex);
        }
        return 0.0;
    }

    double getRxSampleRate() const { // [Sps]
        if (usrp) {
            return usrp->get_rx_rate(currentChannelIndex);
        }
        return 0.0;
    }

    double getMasterClockRate() const { // [Hz]
        if (usrp) {
            return usrp->get_master_clock_rate(0);
        }
        return 0.0;
    }

    bool isAutoMasterClockRate() const {
        return autoMasterClockRate;
    }

    const std::vector<std::string>& getAntennas() const {
        static const std::vector<std::string> none;
        return channelDataAvailable() ? channels[currentChannelIndex].antennas : none;
    }

    const std::vector<std::string>& getClockSources() const {
        return clockSources;
    }

    const std::vector<std::string>& getTimeSources() const {
        return timeSources;
    }

    std::string getClockSource() const {
        return querySource([this]() { return usrp->get_clock_source(0); });
    }

    std::string getTimeSource() const {
        return querySource([this]() { return usrp->get_time_source(0); });
    }

    bool hasMboardSensor(const std::string& name) const {
        return contains(mboardSensors, name);
    }

    std::optional<bool> readMboardSensorBool(const std::string& name) const {
        if (!usrp || !hasMboardSensor(name)) { return std::nullopt; }
        try {
            return usrp->get_mboard_sensor(name, 0).to_bool();
        }
        catch (const std::exception& e) {
            flog::debug("UHD: could not read sensor {0}: {1}", name, e.what());
            return std::nullopt;
        }
    }

    // Sample rates offered to the user. With a fixed master clock rate they are coerced
    // to what the decimation in the FPGA can provide, so the list shows actual rates.
    std::vector<double> getRxSampleRates() const {
        std::vector<double> result;
        if (!usrp) { return result; }

        uhd::meta_range_t rates;
        try {
            rates = usrp->get_rx_rates(currentChannelIndex);
        }
        catch (const std::exception& e) {
            flog::error("UHD: could not query rx sample rates: {0}", e.what());
            return result;
        }
        if (rates.empty()) { return result; }

        if (autoMasterClockRate) {
            // the master clock rate follows the requested sample rate, so the
            // reported rates (derived from the current master clock rate) don't apply
            const double maxRate = masterClockRateRange.empty() ? rates.stop() : masterClockRateRange.stop();
            for (const double rate : rateCandidates()) {
                if (rate <= maxRate) { result.push_back(rate); }
            }
        }
        else {
            // Only rates which the master clock divides into exactly with an even decimation.
            // Odd decimations bypass the half-band filters (CIC rolloff), and rounded rates
            // like 2.36308 MHz are confusing.
            const double masterClockRate = getMasterClockRate();
            std::vector<long> decimations;
            for (const double rate : rateCandidates()) {
                const double decimation = masterClockRate / rate;
                if (std::abs(decimation - std::round(decimation)) < 1e-6 * decimation) {
                    decimations.push_back(std::lround(decimation));
                }
            }
            for (long decimation = 1; decimation <= 1024; decimation *= 2) {
                decimations.push_back(decimation);
            }
            for (const long decimation : decimations) {
                if ((decimation < 1) || ((decimation > 1) && (decimation % 2 != 0))) { continue; }
                const double rate = masterClockRate / decimation;
                // the FPGA doesn't support every decimation, e.g. above 128 only some
                if ((rate >= rates.start()) && (rate <= rates.stop()) && (std::abs(clip(rates, rate) - rate) < 1.0)) {
                    result.push_back(rate);
                }
            }
            if (result.empty()) {
                result.push_back(clip(rates, rates.stop()));
            }
        }
        sortUnique(result);
        return result;
    }

    std::vector<double> getRxBandwidths() const {
        std::vector<double> result;
        if (!channelDataAvailable()) { return result; }
        const uhd::meta_range_t& range = channels[currentChannelIndex].bandwidthRange;
        if (range.empty()) { return result; }

        std::vector<double> candidates = rateCandidates();
        candidates.push_back(range.start());
        candidates.push_back(range.stop());
        for (const double bandwidth : candidates) {
            if ((bandwidth >= range.start()) && (bandwidth <= range.stop())) {
                result.push_back(clip(range, bandwidth));
            }
        }
        sortUnique(result);
        return result;
    }

    // Selectable master clock rates. Empty if the device has a single fixed one.
    std::vector<double> getMasterClockRates() const {
        std::vector<double> result;
        if (masterClockRateRange.empty() || (masterClockRateRange.start() == masterClockRateRange.stop())) {
            return result;
        }

        const bool discrete = std::all_of(masterClockRateRange.begin(), masterClockRateRange.end(), [](const uhd::range_t& range) {
            return range.start() == range.stop();
        });
        if (discrete) {
            for (const auto& range : masterClockRateRange) {
                result.push_back(range.start());
            }
        }
        else {
            static const double candidates[] = { 16e6, 20e6, 23.04e6, 30.72e6, 32e6, 40e6, 46.08e6, 50e6, 56e6, 61.44e6,
                                                 100e6, 122.88e6, 125e6, 153.6e6, 184.32e6, 200e6, 245.76e6, 250e6 };
            for (const double rate : candidates) {
                if ((rate >= masterClockRateRange.start()) && (rate <= masterClockRateRange.stop())) {
                    result.push_back(rate);
                }
            }
        }
        sortUnique(result);
        return result;
    }

    double getRxBandwidthMin() const { // [Hz]
        return channelDataAvailable() ? channels[currentChannelIndex].bandwidthRange.start() : 0.0;
    }

    double getRxBandwidthMax() const { // [Hz]
        return channelDataAvailable() ? channels[currentChannelIndex].bandwidthRange.stop() : 0.0;
    }

    double getRxFrequencyMin() const { // [Hz]
        return channelDataAvailable() ? channels[currentChannelIndex].frequencyRange.start() : 0.0;
    }

    double getRxFrequencyMax() const { // [Hz]
        return channelDataAvailable() ? channels[currentChannelIndex].frequencyRange.stop() : 0.0;
    }

    double getRxGainMin() const { // [dB]
        return channelDataAvailable() ? channels[currentChannelIndex].gainRange.start() : 0.0;
    }

    double getRxGainMax() const { // [dB]
        return channelDataAvailable() ? channels[currentChannelIndex].gainRange.stop() : 0.0;
    }

private:
    struct ChannelInfo {
        uhd::meta_range_t bandwidthRange;
        uhd::meta_range_t frequencyRange;
        uhd::gain_range_t gainRange;
        std::vector<std::string> antennas;
    };

    uhd::rx_streamer::sptr makeRxStreamer(const std::string& format) {
        uhd::stream_args_t stream_args("fc32", format); // complex floats on the host side
        stream_args.channels = std::vector<size_t>{ currentChannelIndex };
        return usrp->get_rx_stream(stream_args);
    }

    void worker(dsp::stream<dsp::complex_t>& stream) {
        if (!usrp) {
            flog::warn("UHD: tried to create worker thread on not yet opened device with serial {0}", device.serial());
            return;
        }
        // create a receive streamer, not every device supports every wire format
        uhd::rx_streamer::sptr rxStream;
        try {
            rxStream = makeRxStreamer(otwFormat);
        }
        catch (const std::exception& e) {
            flog::error("UHD: could not create rx stream with wire format {0}: {1}", otwFormat, e.what());
        }
        if (!rxStream && (otwFormat != DEFAULT_OTW_FORMAT)) {
            flog::warn("UHD: falling back to wire format {0}", DEFAULT_OTW_FORMAT);
            try {
                rxStream = makeRxStreamer(DEFAULT_OTW_FORMAT);
            }
            catch (const std::exception& e) {
                flog::error("UHD: could not create rx stream: {0}", e.what());
            }
        }
        if (!rxStream) {
            return;
        }

        // setup streaming command
        uhd::stream_cmd_t stream_cmd(uhd::stream_cmd_t::STREAM_MODE_START_CONTINUOUS);
        stream.clearWriteStop();
        stream_cmd.stream_now = true;
        rxStream->issue_stream_cmd(stream_cmd);

        // meta-data will be filled in by recv()
        uhd::rx_metadata_t md;
        // allocate buffer to receive with samples
        const size_t maxNumberOfSamples = std::min<size_t>(STREAM_BUFFER_SIZE, rxStream->get_max_num_samps());
        flog::debug("UHD: preparing buffer for up to {0} samples", std::to_string(maxNumberOfSamples));
        double receiveTimeout = 1.5;

        while (receiving) {
            size_t numRxSamps = rxStream->recv(stream.writeBuf, maxNumberOfSamples, md, receiveTimeout, false);

            receiveTimeout = 0.1;

            // handle the error code
            if (md.error_code == uhd::rx_metadata_t::ERROR_CODE_OVERFLOW) {
                flog::warn("UHD: {0}", md.strerror());
            }
            else if (md.error_code != uhd::rx_metadata_t::ERROR_CODE_NONE) {
                flog::error("UHD: error while receiving data: {0}", md.strerror());
                receiving = false;
            }

            if (!stream.swap(numRxSamps)) { break; }
        }

        stream.stopWriter();
        uhd::stream_cmd_t stream_cmd_finish(uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS);
        stream.clearWriteStop();
        rxStream->issue_stream_cmd(stream_cmd_finish);
    }

    void retune() {
        if (usrp && (centerFrequency > 0.0)) {
            setCenterFrequency(centerFrequency);
        }
    }

    // Only B2xx devices derive the master clock rate from the sample rate. They do so
    // unless a master clock rate was passed as device argument.
    bool queryAutoMasterClockRate() const {
        try {
            const uhd::property_tree::sptr tree = usrp->get_tree();
            const uhd::fs_path path("/mboards/0/auto_tick_rate");
            return tree && tree->exists(path) && tree->access<bool>(path).get();
        }
        catch (const std::exception&) {
            return false;
        }
    }

    template <typename F>
    static std::vector<std::string> queryList(const char* what, F&& query) {
        try {
            return query();
        }
        catch (const std::exception& e) {
            flog::debug("UHD: could not query {0}: {1}", what, e.what());
            return {};
        }
    }

    template <typename F>
    std::string querySource(F&& query) const {
        if (!usrp) { return {}; }
        try {
            return query();
        }
        catch (const std::exception&) {
            return {};
        }
    }

    template <typename F>
    static bool tryUhd(const char* what, F&& f) {
        try {
            f();
            return true;
        }
        catch (const std::exception& e) {
            flog::error("UHD: {0} failed: {1}", what, e.what());
            return false;
        }
    }

    static bool contains(const std::vector<std::string>& list, const std::string& value) {
        return std::find(list.begin(), list.end(), value) != list.end();
    }

    static double clip(const uhd::meta_range_t& range, double value) {
        try {
            return range.clip(value, true);
        }
        catch (const std::exception&) {
            return value; // range not sorted, use the value as is
        }
    }

    static void sortUnique(std::vector<double>& values) {
        std::sort(values.begin(), values.end());
        values.erase(std::unique(values.begin(), values.end(), [](double a, double b) { return std::abs(a - b) < 1.0; }), values.end());
    }

    // rates commonly used by SDR++ users and in the cellular/broadcast world, plus every full MHz up to 20 MHz
    static std::vector<double> rateCandidates() {
        std::vector<double> candidates = { 100e3, 125e3, 200e3, 250e3, 500e3, 1.024e6, 1.2e6, 1.92e6, 2.048e6, 2.4e6, 2.56e6,
                                           3.2e6, 3.84e6, 6.144e6, 7.68e6, 12.5e6, 15.36e6, 23.04e6, 25e6, 30.72e6, 32e6,
                                           40e6, 46.08e6, 50e6, 56e6, 61.44e6, 100e6, 122.88e6, 125e6, 153.6e6, 200e6, 245.76e6, 250e6 };
        for (int mhz = 1; mhz <= 20; ++mhz) {
            candidates.push_back(mhz * 1e6);
        }
        return candidates;
    }

    bool channelDataAvailable() const {
        return currentChannelIndex < channels.size();
    }

    size_t currentChannelIndex = 0;
    Device device;
    std::atomic<bool> receiving = false;
    std::thread receivingThread;
    dsp::stream<dsp::complex_t>* activeStream = nullptr; // set while receiving
    uhd::usrp::multi_usrp::sptr usrp = nullptr;
    std::vector<ChannelInfo> channels;
    std::vector<std::string> clockSources;
    std::vector<std::string> timeSources;
    std::vector<std::string> mboardSensors;
    uhd::meta_range_t masterClockRateRange;
    bool autoMasterClockRate = false;
    double centerFrequency = 0.0; // last requested frequency [Hz], 0 if not tuned yet
    double loOffset = 0.0;        // [Hz]
    bool integerN = false;
    std::string otwFormat = DEFAULT_OTW_FORMAT;
};
