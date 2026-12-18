#include "../../trunk-recorder/call_concluder/call_concluder.h"
#include "../../trunk-recorder/plugin_manager/plugin_api.h"
#include "../../trunk-recorder/recorders/recorder.h"
#include "../../trunk-recorder/source.h"
#include <boost/dll/alias.hpp> // for BOOST_DLL_ALIAS
#include <boost/foreach.hpp>
#include <boost/asio.hpp>
#include <boost/array.hpp>
#include <boost/unordered_map.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/thread/locks.hpp>
#include <boost/exception/diagnostic_information.hpp>
#include <curl/curl.h>
#include <chrono>
#include <cmath>
#include <deque>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include "callstream_v2_audio.h"
#include "callstream_v3_capture.h"
#include "callstream_archive_name.h"

using namespace boost::asio;
namespace asio = boost::asio;
using tcp = asio::ip::tcp;

enum callstream_err {
  e_success = 0,
  e_call_already_exists,
  e_call_doesnt_exist,
  e_insertion_failure,
  e_max = 0xffffffff
};

// Audio filtering configuration
struct audio_filter_config_t {
  bool enabled = true;

  // Spike clipping configuration
  struct {
    bool enabled = true;
    int threshold_percent = 85;  // Percentage of INT16_MAX (32767)
    float clip_factor = 0.9f;    // How much to reduce spikes (0.5-1.0)
    int16_t threshold = 27852;   // Calculated threshold value (85% of 32767)
  } spike_clipping;

  // Smoothing configuration
  struct {
    bool enabled = false;
    int window_size = 5;         // Number of samples for moving average
  } smoothing;

  // High-pass filter configuration
  struct {
    bool enabled = false;
    int cutoff_hz = 200;         // Cutoff frequency in Hz
    float alpha = 0.0f;          // Filter coefficient (calculated from cutoff)
  } high_pass_filter;
};

static inline int16_t clamp_int16(float value) {
  if (value > 32767.0f) {
    return 32767;
  }
  if (value < -32768.0f) {
    return -32768;
  }
  return static_cast<int16_t>(value);
}

static inline int16_t median3_int16(int16_t a, int16_t b, int16_t c) {
  if (a > b) std::swap(a, b);
  if (b > c) std::swap(b, c);
  if (a > b) std::swap(a, b);
  return b;
}

// Parse audio filtering configuration from JSON
audio_filter_config_t parse_audio_filter_config(json config_data) {
  audio_filter_config_t cfg;

  if (!config_data.contains("audio_filtering")) {
    return cfg;
  }

  auto& af = config_data["audio_filtering"];

  // Main enabled flag
  cfg.enabled = af.value("enabled", true);

  // Spike clipping
  if (af.contains("spike_clipping")) {
    auto& sc = af["spike_clipping"];
    cfg.spike_clipping.enabled = sc.value("enabled", true);
    cfg.spike_clipping.threshold_percent = std::clamp(sc.value("threshold_percent", 85), 1, 100);
    cfg.spike_clipping.clip_factor = std::clamp(sc.value("clip_factor", 0.9f), 0.0f, 1.0f);
    // Calculate threshold value from percentage (INT16_MAX = 32767)
    cfg.spike_clipping.threshold = static_cast<int16_t>(32767 * cfg.spike_clipping.threshold_percent / 100.0f);
  } else {
    // Default threshold calculation
    cfg.spike_clipping.threshold = static_cast<int16_t>(32767 * cfg.spike_clipping.threshold_percent / 100.0f);
  }

  // Smoothing
  if (af.contains("smoothing")) {
    auto& sm = af["smoothing"];
    cfg.smoothing.enabled = sm.value("enabled", false);
    cfg.smoothing.window_size = std::max(1, sm.value("window_size", 5));
  }

  // High-pass filter
  if (af.contains("high_pass_filter")) {
    auto& hp = af["high_pass_filter"];
    cfg.high_pass_filter.enabled = hp.value("enabled", false);
    cfg.high_pass_filter.cutoff_hz = std::max(1, hp.value("cutoff_hz", 200));
  }

  return cfg;
}

class calldata_t {
public:
  calldata_t() {
    mutex = std::make_shared<boost::shared_mutex>();
    magic = 0;
    json_length = 0;
    sample_count = 0;
    // Filter state initialization
    hp_state = 0.0f;
    prev_sample = 0;
    hp_alpha = 0.0f;
    smoothing_state = 0.0f;
    smoothing_initialized = false;
    clip_prev_sample = 0;
    clip_prev2_sample = 0;
    hp_events = 0;
    clip_events = 0;
    smooth_events = 0;
    max_abs_input = 0;
    max_abs_output = 0;
    smoothing_buffer.clear();
  }
  int magic;
  size_t json_length;
  int sample_count;
  std::string json_string;
  std::shared_ptr<boost::shared_mutex> mutex; // protects samples
  std::vector<int16_t> samples;

  // Audio filtering state
  std::deque<int16_t> smoothing_buffer;
  int smoothing_window = 5;
  float hp_state;      // High-pass filter state (y[n-1])
  int16_t prev_sample; // Previous sample for high-pass filter (x[n-1])
  float hp_alpha;      // DC-blocker feedback coefficient
  float smoothing_state;
  bool smoothing_initialized;
  int16_t clip_prev_sample;
  int16_t clip_prev2_sample;
  uint64_t hp_events;
  uint64_t clip_events;
  uint64_t smooth_events;
  int32_t max_abs_input;
  int32_t max_abs_output;
};

class sftp_buffer_info_t {
  public:
    const char* pointer;
    size_t size_left;
};

class sftp_client_info_t {
  public:
    std::string server_address;
    std::string user;
    std::string password;
    std::string dest;
    bool enabled;
    bool verbose;

    sftp_client_info_t() {
      enabled = false;
      verbose = false;
    }
};

class callstream_t { 
  public:

    callstream_t() {
      mutex = std::make_shared<boost::shared_mutex>();
    }

    unsigned long TGID;
    std::string short_name;
    std::shared_ptr<boost::shared_mutex> mutex; // protects call_data
    boost::unordered_map<std::string, std::shared_ptr<calldata_t>> call_data;
};

std::vector<std::shared_ptr<callstream_t>> g_callstreams;
asio::io_context g_context;
asio::io_service::work g_work(g_context);
std::thread g_WorkerThread;
audio_filter_config_t g_audio_filter_config;  // Global audio filter configuration

struct rf_telemetry_config_t {
  bool enabled = false;
  double sample_interval_seconds = 15.0;
};

struct rf_telemetry_state_t {
  double sample_elapsed_seconds = 0.0;
  double low_decode_seconds = 0.0;
  bool was_low_decode = false;
};

rf_telemetry_config_t g_rf_telemetry_config;
std::unordered_map<System *, rf_telemetry_state_t> g_rf_telemetry_state;

class Call_Stream : public Plugin_Api {

  public:
  
  Call_Stream() {
    num_clients = 0;
  }

  int parse_config(json config_data) override {
    if (!config_data.contains("clients")) {
      BOOST_LOG_TRIVIAL(info) << "Invalid plugin configuration: clients block is required";
      return 1;
    }
    if (!config_data.contains("streams")) {
      BOOST_LOG_TRIVIAL(info) << "Invalid plugin configuration: at least one stream is required";
      return 1;
    }
    if (config_data.contains("sftp_info")) {
      auto info = config_data["sftp_info"];
      if (!info.contains("server_address") || !info.contains("user") ||
          !info.contains("password") || !info.contains("dest")) {
            BOOST_LOG_TRIVIAL(info) << "Invalid plugin configuration: invalid SFTP info.";
            return 1;
      }
      if (info.contains("verbose")) {
        sftp_client_info.verbose = info.value("verbose", false);
      }
      sftp_client_info.server_address = info["server_address"];
      sftp_client_info.user = info["user"];
      sftp_client_info.password = info["password"];
      sftp_client_info.dest = info["dest"];
      sftp_client_info.enabled = true;
    }
    for (json client : config_data["clients"]) {
      if (++num_clients > 6)
      {
        BOOST_LOG_TRIVIAL(info) << "Invalid plugin configuration: max 6 clients.";
        return 1;
      }
      if (!client.contains("address") || !client.contains("port")) {
        BOOST_LOG_TRIVIAL(info) << "Invalid plugin configuration: client object must have address and port.";
        return 1;
      }
      clients[num_clients-1].address(asio::ip::address::from_string(client["address"]));
      clients[num_clients-1].port(client["port"]);
      BOOST_LOG_TRIVIAL(info) << "streaming to client " << clients[num_clients-1].address() <<":" << clients[num_clients-1].port();
    }
    for (json element : config_data["streams"]) {
      auto callstream = std::make_shared<callstream_t>();
      callstream->TGID = element["TGID"];
      callstream->short_name = element.value("shortName", "");
      BOOST_LOG_TRIVIAL(info) << "streaming from TGID " << callstream->TGID << " on System " << callstream->short_name;
      g_callstreams.push_back(callstream);
    }

    // Parse audio filtering configuration
    g_audio_filter_config = parse_audio_filter_config(config_data);

    if (config_data.contains("rf_telemetry")) {
      auto &telemetry = config_data["rf_telemetry"];
      g_rf_telemetry_config.enabled = telemetry.value("enabled", false);
      g_rf_telemetry_config.sample_interval_seconds = std::clamp(telemetry.value("sample_interval_seconds", 15.0), 3.0, 300.0);
    }
    BOOST_LOG_TRIVIAL(info) << "libcallstream: RF telemetry " << (g_rf_telemetry_config.enabled ? "enabled" : "disabled")
                            << " (sample interval " << g_rf_telemetry_config.sample_interval_seconds << "s)";

    // Log audio filter configuration
    BOOST_LOG_TRIVIAL(info) << "libcallstream: audio filtering " << (g_audio_filter_config.enabled ? "enabled" : "disabled");
    if (g_audio_filter_config.enabled) {
      BOOST_LOG_TRIVIAL(info) << "libcallstream:   spike_clipping: "
        << (g_audio_filter_config.spike_clipping.enabled ? "enabled" : "disabled")
        << " (threshold=" << g_audio_filter_config.spike_clipping.threshold_percent << "%, factor="
        << g_audio_filter_config.spike_clipping.clip_factor << ")";
      BOOST_LOG_TRIVIAL(info) << "libcallstream:   smoothing: "
        << (g_audio_filter_config.smoothing.enabled ? "enabled" : "disabled")
        << " (window=" << g_audio_filter_config.smoothing.window_size << ")";
      BOOST_LOG_TRIVIAL(info) << "libcallstream:   high_pass_filter: "
        << (g_audio_filter_config.high_pass_filter.enabled ? "enabled" : "disabled")
        << " (cutoff=" << g_audio_filter_config.high_pass_filter.cutoff_hz << "Hz)";
    }

    // Calculate high-pass filter coefficient if enabled
    // Sample rate is 8000 Hz for P25 digital audio
    const float sample_rate = 8000.0f;
    if (g_audio_filter_config.high_pass_filter.enabled) {
      float fc = static_cast<float>(g_audio_filter_config.high_pass_filter.cutoff_hz);
      // DC-blocking high-pass: y[n] = x[n] - x[n-1] + alpha * y[n-1]
      // alpha in (0,1) controls low-frequency rejection and speech preservation.
      constexpr float pi = 3.14159265358979323846f;
      const float normalized = 2.0f * pi * fc / sample_rate;
      g_audio_filter_config.high_pass_filter.alpha = std::exp(-normalized);
      g_audio_filter_config.high_pass_filter.alpha = std::clamp(g_audio_filter_config.high_pass_filter.alpha, 0.0f, 0.9999f);
      BOOST_LOG_TRIVIAL(debug) << "libcallstream: calculated high-pass filter alpha="
        << g_audio_filter_config.high_pass_filter.alpha;
    }

    return 0;
  }

  int system_rates(std::vector<System *> systems, float timeDiff) override {
    if (!g_rf_telemetry_config.enabled || timeDiff <= 0) {
      return 0;
    }

    for (System *system : systems) {
      if (system == nullptr || system->control_channel_count() == 0) {
        continue;
      }

      int decode_rate = static_cast<int>(std::floor(system->get_message_count() / timeDiff));
      auto &state = g_rf_telemetry_state[system];
      bool low_decode = decode_rate < 2;

      if (low_decode) {
        state.low_decode_seconds += timeDiff;
      } else if (state.was_low_decode) {
        json event = make_rf_event("control_channel_reacquired", system, decode_rate);
        event["lowDecodeSeconds"] = state.low_decode_seconds;
        emit_rf_event(event);
        state.low_decode_seconds = 0.0;
      }
      state.was_low_decode = low_decode;

      state.sample_elapsed_seconds += timeDiff;
      if (state.sample_elapsed_seconds >= g_rf_telemetry_config.sample_interval_seconds) {
        json event = make_rf_event("rf_sample", system, decode_rate);
        event["sampleWindowSeconds"] = timeDiff;
        event["lowDecodeSeconds"] = state.low_decode_seconds;
        emit_rf_event(event);
        state.sample_elapsed_seconds = std::fmod(state.sample_elapsed_seconds, g_rf_telemetry_config.sample_interval_seconds);
      }
    }

    return 0;
  }

  int call_start(Call *call) override {
    auto callstream = find_callstream(call);
    if (callstream == nullptr) { // not interested in this call's system/TG
      return 0;
    }
    auto unique_id = make_unique_id(call->get_call_num());
    if (add_call(callstream, unique_id) == e_call_already_exists) {
      // this callback can be invoked multiple times for a "call" (eg, in the case of a grant)
      BOOST_LOG_TRIVIAL(debug) << "libcallstream: call_start: call id " << unique_id << " already exists in callstream list.";
      return 0;
    }
    BOOST_LOG_TRIVIAL(debug) << "libcallstream: call_start: inserted callstream for call id " << unique_id;
    return 0;
  }

  int call_end(Call_Data_t call_info) override {
    auto callstream = find_callstream(call_info);
    if (callstream == nullptr) { // not interested in this call's system/TG
      return 0;
    }
    auto unique_id = make_unique_id(call_info.call_num);
    auto call_data = get_call_data(callstream, unique_id);
    if (call_data == nullptr) { // this is unexpected
      BOOST_LOG_TRIVIAL(error) << "libcallstream: call_end: call id " << unique_id << " not found.";
      return 0;
    }
    if (call_data->sample_count == 0 || call_data->samples.size() == 0) {
      BOOST_LOG_TRIVIAL(warning) << "libcallstream: call_end callstream with call id " << unique_id << " has no samples.";
      destroy_call(callstream, unique_id);
      return 0;
    }
    std::string audio_mapping_status;
    std::vector<size_t> retained_transmission_indices;
    const bool exact_audio_mapping = prepare_transmission_audio(
        call_data, call_info, audio_mapping_status, retained_transmission_indices);
    if (!call_info.transmission_list.empty() && retained_transmission_indices.empty() &&
        exact_audio_mapping && audio_mapping_status == "exact_reconstructed") {
      BOOST_LOG_TRIVIAL(info) << "libcallstream: omitting call " << call_info.call_num
                              << " because it contains no identified or acoustically non-empty transmissions";
      destroy_call(callstream, unique_id);
      return 0;
    }
    json transmissions = json::array();
    int64_t start_sample = 0;
    for (size_t transmission_index : retained_transmission_indices) {
      const auto& transmission = call_info.transmission_list[transmission_index];
      json item = {
          {"SourceId", transmission.source > 0 ? json(transmission.source) : json(nullptr)},
          {"SourceIdProvenance", "unknown"},
          {"StartStatus", callstream_v3::transmission_start_status(
              call_info.started_from_update,
              transmission_index == 0)},
          {"Talkgroup", transmission.talkgroup},
          {"StartTimeMs", transmission.start_time_ms},
          {"StopTimeMs", transmission.stop_time_ms},
          {"SampleCount", transmission.sample_count},
          {"Frequency", call_info.freq},
          {"TdmaSlot", transmission.slot},
          {"ErrorCount", transmission.error_count},
          {"SpikeCount", transmission.spike_count}
      };
      if (exact_audio_mapping) {
        item["StartSample"] = start_sample;
        start_sample += transmission.sample_count;
      } else {
        item["StartSample"] = nullptr;
      }
      transmissions.push_back(std::move(item));
    }

    json json_object = {
        {"SchemaVersion", 3},
        {"ChannelAssignmentStart", callstream_v3::channel_assignment_start(call_info.started_from_update)},
        {"BeginsChannelAssignment", !call_info.started_from_update},
        {"PossiblyIncompleteTransmissionStartTimeMs",
         call_info.started_from_update && !call_info.transmission_list.empty()
             ? json(call_info.transmission_list.front().start_time_ms)
             : json(nullptr)},
        {"SystemNumber", call_info.sys_num},
        {"Talkgroup", call_info.talkgroup},
        {"PatchedTalkgroups",call_info.patched_talkgroups},
        {"Frequency", call_info.freq},
        {"SystemShortName", call_info.short_name},
        {"CallId", call_info.call_num},
        {"StartTime", call_info.start_time},
        {"StopTime", call_info.stop_time},
        {"StartTimeMs", call_info.start_time_ms},
        {"StopTimeMs", call_info.stop_time_ms},
        {"SampleRate", 8000},
        {"AudioMappingStatus", audio_mapping_status},
        {"Transmissions", std::move(transmissions)},
    };
    call_data->magic = 0x415A5A50; // 'pzza'
    call_data->json_string = json_object.dump();
    call_data->json_length = call_data->json_string.length();
    if (g_audio_filter_config.enabled) {
      BOOST_LOG_TRIVIAL(debug) << "libcallstream: filter stats call id " << unique_id
        << " in_peak=" << call_data->max_abs_input
        << " out_peak=" << call_data->max_abs_output
        << " hp_events=" << call_data->hp_events
        << " clip_events=" << call_data->clip_events
        << " smooth_events=" << call_data->smooth_events;
    }
    send(callstream, call_data, unique_id);
    return 0;
  }

  int audio_stream(Call *call, Recorder *recorder, int16_t *samples, int sampleCount) override {
    auto callstream = find_callstream(call);
    if (callstream == nullptr) { // not interested in this call's system/TG
      return 0;
    }
    auto unique_id = make_unique_id(call->get_call_num());
    auto call_data = get_call_data(callstream, unique_id);
    if (call_data == nullptr) { // this is unexpected
      BOOST_LOG_TRIVIAL(error) << "libcallstream: audio_stream: call id " << unique_id << " not found.";
      return 0;
    }
    add_call_samples(call_data, samples, sampleCount);
    BOOST_LOG_TRIVIAL(debug) << "libcallstream: audio_stream: inserted " << sampleCount << " samples for call id " << unique_id;
    return 0;
  }
  
  int start() override {
    BOOST_LOG_TRIVIAL(info) << "libcallstream: starting plugin...";
    // launch an I/O worker thread to handle socket operations
    g_WorkerThread = std::thread([this](){ g_context.run(); });
    BOOST_LOG_TRIVIAL(info) << "libcallstream: successfully started.";
    return 0;
  }
  
  int stop() override {
    BOOST_LOG_TRIVIAL(info) << "libcallstream: stopping plugin...";
    g_context.stop(); // stop I/O work
    g_WorkerThread.join();
    BOOST_LOG_TRIVIAL(info) << "libcallstream: successfully stopped.";
    return 0;
  }

  static boost::shared_ptr<Call_Stream> create() {
    return boost::shared_ptr<Call_Stream>(
        new Call_Stream());
  }

private:

  void reset_call_audio(calldata_t* call_data) {
    auto mut = call_data->mutex;
    boost::lock_guard<boost::shared_mutex> lock(*mut);
    call_data->sample_count = 0;
    call_data->samples.clear();
    call_data->smoothing_buffer.clear();
    call_data->hp_state = 0.0f;
    call_data->prev_sample = 0;
    call_data->smoothing_state = 0.0f;
    call_data->smoothing_initialized = false;
    call_data->clip_prev_sample = 0;
    call_data->clip_prev2_sample = 0;
    call_data->hp_events = 0;
    call_data->clip_events = 0;
    call_data->smooth_events = 0;
    call_data->max_abs_input = 0;
    call_data->max_abs_output = 0;
  }

  bool prepare_transmission_audio(calldata_t* call_data, const Call_Data_t& call_info,
                                  std::string& mapping_status,
                                  std::vector<size_t>& retained_indices) {
    retained_indices.clear();
    retained_indices.reserve(call_info.transmission_list.size());
    for (size_t index = 0; index < call_info.transmission_list.size(); ++index) {
      retained_indices.push_back(index);
    }
    int64_t expected_samples = 0;
    for (size_t index = 0; index < call_info.transmission_list.size(); ++index) {
      const auto& transmission = call_info.transmission_list[index];
      if (transmission.sample_count <= 0 ||
          expected_samples > std::numeric_limits<int>::max() - transmission.sample_count) {
        mapping_status = "unavailable";
        return false;
      }
      expected_samples += transmission.sample_count;
    }

    std::vector<size_t> filtered_indices;
    filtered_indices.reserve(retained_indices.size());
    for (size_t index : retained_indices) {
      const auto& transmission = call_info.transmission_list[index];
      if (transmission.source > 0) {
        filtered_indices.push_back(index);
        continue;
      }

      std::vector<int16_t> samples;
      unsigned int sample_rate = 0;
      if (!callstream_v2::read_pcm16_mono_wav(transmission.filename, samples, sample_rate) ||
          sample_rate != 8000 || samples.size() != static_cast<size_t>(transmission.sample_count)) {
        BOOST_LOG_TRIVIAL(warning) << "libcallstream: could not inspect source-less transmission audio from "
                                   << transmission.filename << "; retaining it for call " << call_info.call_num;
        filtered_indices.push_back(index);
        continue;
      }
      if (callstream_v2::should_retain_transmission(transmission.source, samples)) {
        filtered_indices.push_back(index);
      } else {
        BOOST_LOG_TRIVIAL(info) << "libcallstream: omitting source-less acoustically empty transmission from call "
                                << call_info.call_num << " (samples=" << transmission.sample_count << ")";
      }
    }

    const bool excluded_empty_transmission = filtered_indices.size() != retained_indices.size();
    if (excluded_empty_transmission) {
      std::vector<std::vector<int16_t>> filtered_audio;
      filtered_audio.reserve(filtered_indices.size());
      bool reconstruction_available = true;
      for (size_t index : filtered_indices) {
        const auto& transmission = call_info.transmission_list[index];
        std::vector<int16_t> samples;
        unsigned int sample_rate = 0;
        if (!callstream_v2::read_pcm16_mono_wav(transmission.filename, samples, sample_rate) ||
            sample_rate != 8000 || samples.size() != static_cast<size_t>(transmission.sample_count)) {
          reconstruction_available = false;
          BOOST_LOG_TRIVIAL(error) << "libcallstream: cannot remove empty transmission because exact retained audio is unavailable from "
                                   << transmission.filename << " for call " << call_info.call_num;
          break;
        }
        filtered_audio.push_back(std::move(samples));
      }

      if (reconstruction_available) {
        retained_indices = std::move(filtered_indices);
        reset_call_audio(call_data);
        for (auto& samples : filtered_audio) {
          add_call_samples(call_data, samples.data(), static_cast<int>(samples.size()));
        }
        mapping_status = "exact_reconstructed";
        return true;
      }
    }

    {
      auto mut = call_data->mutex;
      boost::shared_lock<boost::shared_mutex> lock(*mut);
      if (!call_info.transmission_list.empty() &&
          call_data->sample_count == expected_samples &&
          call_data->samples.size() == static_cast<size_t>(expected_samples)) {
        mapping_status = "exact_live";
        return true;
      }
    }

    BOOST_LOG_TRIVIAL(warning) << "libcallstream: live PCM does not match retained transmission sample count; rebuilding exact payload for call "
                               << call_info.call_num;
    std::vector<std::vector<int16_t>> transmission_audio;
    transmission_audio.reserve(call_info.transmission_list.size());
    unsigned int common_sample_rate = 0;
    for (const auto& transmission : call_info.transmission_list) {
      std::vector<int16_t> samples;
      unsigned int sample_rate = 0;
      if (!callstream_v2::read_pcm16_mono_wav(transmission.filename, samples, sample_rate) ||
          samples.size() != static_cast<size_t>(transmission.sample_count) ||
          (common_sample_rate != 0 && common_sample_rate != sample_rate)) {
        BOOST_LOG_TRIVIAL(error) << "libcallstream: unable to reconstruct exact transmission audio from "
                                 << transmission.filename << " for call " << call_info.call_num;
        mapping_status = "unavailable";
        return false;
      }
      common_sample_rate = sample_rate;
      transmission_audio.push_back(std::move(samples));
    }

    if (common_sample_rate != 8000 || transmission_audio.empty()) {
      mapping_status = "unavailable";
      return false;
    }

    reset_call_audio(call_data);
    for (auto& samples : transmission_audio) {
      add_call_samples(call_data, samples.data(), static_cast<int>(samples.size()));
    }
    mapping_status = "exact_reconstructed";
    return true;
  }

  json make_rf_event(const char *event_name, System *system, int decode_rate) {
    Source *source = system->get_source();
    return {
        {"schemaVersion", 1},
        {"event", event_name},
        {"timestampUnixMs", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()},
        {"systemShortName", system->get_short_name()},
        {"systemType", system->get_system_type()},
        {"controlChannelHz", system->get_current_control_channel()},
        {"decodeRate", decode_rate},
        {"frequencyErrorHz", system->get_freq_error()},
        {"sourceIndex", source == nullptr ? -1 : source->get_num()},
        {"sourceCenterHz", source == nullptr ? 0 : source->get_center()},
        {"sourceSampleRate", source == nullptr ? 0 : source->get_rate()},
        {"sourceErrorHz", source == nullptr ? 0 : source->get_error()},
        {"sourceDriver", source == nullptr ? "" : source->get_driver()},
        {"sourceDevice", source == nullptr ? "" : source->get_device()}};
  }

  void emit_rf_event(const json &event) {
    BOOST_LOG_TRIVIAL(info) << "PIZZAWAVE_RF " << event.dump();
  }

  inline std::string make_unique_id(long call_id) {
    // NB: TR engine should really provide this to us as UUID so plugins arent all doing different IDs.
    return boost::str(boost::format("%1%") % call_id);
  }

  callstream_t* find_callstream(Call_Data_t call_info) {
    auto short_name = call_info.short_name;
    auto patched_talkgroups = call_info.patched_talkgroups;
    if (patched_talkgroups.size() == 0){
      patched_talkgroups.push_back(call_info.talkgroup);
    }
    return find_callstream_internal(short_name, patched_talkgroups);
  }

  callstream_t* find_callstream(Call *call) {
    auto short_name = call->get_system()->get_short_name();
    auto patched_talkgroups = call->get_system()->get_talkgroup_patch(call->get_talkgroup());
    if (patched_talkgroups.size() == 0){
      patched_talkgroups.push_back(call->get_talkgroup());
    }
    return find_callstream_internal(short_name, patched_talkgroups);
  }

  callstream_t* find_callstream_internal(std::string short_name, std::vector<unsigned long> patched_talkgroups) {
    BOOST_FOREACH (auto& callstream, g_callstreams){
      if (0==callstream->short_name.compare(short_name) || (0==callstream->short_name.compare(""))){
        BOOST_FOREACH (auto& TGID, patched_talkgroups){
          if ((TGID==callstream->TGID || callstream->TGID==0)){  //setting TGID to 0 in the config file will stream everything
            return callstream.get();
          }
        }
      }
    }
    return nullptr;
  }

  callstream_err add_call(callstream_t* callstream, std::string unique_id) {
    auto mut = callstream->mutex;
    boost::lock_guard<boost::shared_mutex> lock2(*mut); // we need exclusive access while modifying the vector
    auto match = callstream->call_data.find(unique_id);
    if (match != callstream->call_data.end()) {
      return e_call_already_exists;
    }
    auto [_, success] = callstream->call_data.try_emplace(unique_id, std::make_shared<calldata_t>());
    return success ? e_success : e_insertion_failure;
  }

  calldata_t* get_call_data(callstream_t* callstream, std::string unique_id) {
    auto mut = callstream->mutex;
    boost::shared_lock<boost::shared_mutex> lock(*mut); // we need shared access while reading the vector
    auto match = callstream->call_data.find(unique_id);
    if (match == callstream->call_data.end()) {
      return nullptr;
    }
    return match->second.get();
  }

  void add_call_samples(calldata_t* call_data, int16_t *samples, int sample_count) {
    auto mut = call_data->mutex;
    boost::lock_guard<boost::shared_mutex> lock(*mut); // we need exclusive access while updating
    call_data->sample_count += sample_count;

    // Initialize filter parameters from global config
    call_data->smoothing_window = g_audio_filter_config.smoothing.window_size;
    call_data->hp_alpha = g_audio_filter_config.high_pass_filter.alpha;
    const float smoothing_beta = 2.0f / static_cast<float>(call_data->smoothing_window + 1);

    for (int i = 0; i < sample_count; i++) {
      int16_t sample = samples[i];
      int16_t original_sample = sample;  // Keep original for all filters
      int32_t abs_input = std::abs(static_cast<int32_t>(original_sample));
      if (abs_input > call_data->max_abs_input) {
        call_data->max_abs_input = abs_input;
      }

      if (g_audio_filter_config.enabled) {
        // Strategy 1: Spike Detection and Soft Clipping (applied first to avoid HP amplifying clicks)
        if (g_audio_filter_config.spike_clipping.enabled) {
          const int32_t threshold = g_audio_filter_config.spike_clipping.threshold;
          const float clip_factor = g_audio_filter_config.spike_clipping.clip_factor;

          // Delta limiter catches narrow clicks even when absolute amplitude is modest.
          const int32_t delta_limit = std::max<int32_t>(256, threshold / 10);
          int32_t delta = static_cast<int32_t>(sample) - static_cast<int32_t>(call_data->clip_prev_sample);
          int32_t abs_delta = std::abs(delta);
          if (abs_delta > delta_limit) {
            const int32_t sign = (delta < 0) ? -1 : 1;
            const float excess = static_cast<float>(abs_delta - delta_limit);
            const float limited_abs_delta = static_cast<float>(delta_limit) + excess * clip_factor;
            sample = clamp_int16(static_cast<float>(call_data->clip_prev_sample) + (static_cast<float>(sign) * limited_abs_delta));
            call_data->clip_events++;
          }

          // Median suppresses isolated impulse outliers with minimal impact to speech.
          int32_t d1 = std::abs(static_cast<int32_t>(sample) - static_cast<int32_t>(call_data->clip_prev_sample));
          int32_t d2 = std::abs(static_cast<int32_t>(sample) - static_cast<int32_t>(call_data->clip_prev2_sample));
          if (d1 > delta_limit && d2 > delta_limit) {
            sample = median3_int16(sample, call_data->clip_prev_sample, call_data->clip_prev2_sample);
            call_data->clip_events++;
          }

          int32_t abs_sample = std::abs(static_cast<int32_t>(sample));
          if (abs_sample > g_audio_filter_config.spike_clipping.threshold) {
            // Soft clip only the amount above threshold; preserves normal speech dynamics.
            const int32_t sign = (sample < 0) ? -1 : 1;
            const float excess = static_cast<float>(abs_sample - threshold);
            const float clipped_abs = static_cast<float>(threshold) + excess * clip_factor;
            sample = clamp_int16(static_cast<float>(sign) * clipped_abs);
            call_data->clip_events++;
          }
          call_data->clip_prev2_sample = call_data->clip_prev_sample;
          call_data->clip_prev_sample = sample;
        }

        // Strategy 3: DC-blocking high-pass filter
        if (g_audio_filter_config.high_pass_filter.enabled) {
          float sample_f = static_cast<float>(sample);
          // y[n] = x[n] - x[n-1] + alpha * y[n-1]
          float filtered = sample_f - static_cast<float>(call_data->prev_sample) + (call_data->hp_alpha * call_data->hp_state);
          call_data->prev_sample = sample;
          call_data->hp_state = filtered;
          sample = clamp_int16(filtered);
          call_data->hp_events++;
        }

        // Strategy 2: Exponential smoothing (less speech smearing than moving average)
        if (g_audio_filter_config.smoothing.enabled) {
          if (!call_data->smoothing_initialized) {
            call_data->smoothing_state = static_cast<float>(sample);
            call_data->smoothing_initialized = true;
          } else {
            call_data->smoothing_state += smoothing_beta * (static_cast<float>(sample) - call_data->smoothing_state);
          }
          int16_t smoothed = clamp_int16(call_data->smoothing_state);
          if (smoothed != sample) {
            call_data->smooth_events++;
          }
          sample = smoothed;
        }
      }

      int32_t abs_output = std::abs(static_cast<int32_t>(sample));
      if (abs_output > call_data->max_abs_output) {
        call_data->max_abs_output = abs_output;
      }

      call_data->samples.push_back(sample);
    }
  }

  void destroy_call(callstream_t* callstream, std::string unique_id) {
    auto mut = callstream->mutex;
    boost::lock_guard<boost::shared_mutex> lock(*mut); // we need exclusive access while modifying the vector
    callstream->call_data.erase(unique_id);
  }

  void send(callstream_t* callstream, calldata_t* call_data, std::string unique_id) {
    //
    // Optionally send to an sftp server (sync)
    //
    if (sftp_client_info.enabled) {
      send_sftp(call_data);
    }

    for (int i = 0; i < num_clients; i++) {
      send_to_client(clients[i], callstream, call_data, unique_id);
    }
    
    destroy_call(callstream, unique_id);
  }

  void send_to_client(tcp::endpoint& client, callstream_t* callstream, calldata_t* call_data, std::string unique_id) {
    auto address = client.address().to_string();
    try {
      auto sock = std::make_unique<tcp::socket>(g_context); // run on I/O worker thread we created
      sock->open(tcp::v4());
      sock->set_option(boost::asio::socket_base::keep_alive(true));
      std::chrono::milliseconds span(1000);
      std::future<void> status = sock->async_connect(client, asio::use_future);
      if (status.wait_for(span) == std::future_status::timeout) {
        BOOST_LOG_TRIVIAL(error) << "libcallstream: client " << address << " unavailable, ignoring";
        destroy_call(callstream, unique_id);
        return;
      }
      std::vector<boost::asio::const_buffer> send_buffers; // order matters!
      send_buffers.push_back(buffer(&call_data->magic, sizeof(call_data->magic)));
      send_buffers.push_back(buffer(&call_data->json_length, sizeof(call_data->json_length)));
      send_buffers.push_back(buffer(&call_data->sample_count, sizeof(call_data->sample_count)));
      send_buffers.push_back(buffer(call_data->json_string));
      send_buffers.push_back(buffer(call_data->samples.data(), call_data->sample_count * sizeof(int16_t)));
      auto result = async_write(*sock, send_buffers, asio::use_future);
      auto bytesSent = result.get(); // block on I/O thread
      size_t total_size = 0;
      BOOST_FOREACH(auto& entry, send_buffers) {
        total_size += entry.size();
      }
      if (bytesSent != total_size) {
        BOOST_LOG_TRIVIAL(error) << "libcallstream: only sent " << bytesSent << " of " << total_size << " to client " << address;
      }
      else {
        BOOST_LOG_TRIVIAL(info) << "libcallstream: sent call data (" << total_size << " bytes) to client " << address;
      }
    }
    catch(const boost::system::system_error& ex) {
      if ((boost::asio::error::eof == ex.code()) ||
          (boost::asio::error::connection_reset == ex.code()) ||
          (boost::asio::error::broken_pipe == ex.code())) {
        BOOST_LOG_TRIVIAL(warning) << "libcallstream: socket send failed, client " << address << " has disconnected";
      }
      else {
        BOOST_LOG_TRIVIAL(error) << "libcallstream: socket send failed for client " << address << ": " << ex.what();
      }
    }
  }

  void send_sftp(calldata_t* call_data) {
    //
    // Init CURL
    //
    CURL* curl = curl_easy_init();
    if(!curl) {
      BOOST_LOG_TRIVIAL(error) << "libcallstream: CURL object null";
      return;
    }

    //
    // Create a flattened buffer
    //
    std::vector<boost::asio::const_buffer> send_buffers; // order matters!
    send_buffers.push_back(buffer(&call_data->magic, sizeof(call_data->magic)));
    send_buffers.push_back(buffer(&call_data->json_length, sizeof(call_data->json_length)));
    send_buffers.push_back(buffer(&call_data->sample_count, sizeof(call_data->sample_count)));
    send_buffers.push_back(buffer(call_data->json_string));
    send_buffers.push_back(buffer(call_data->samples.data(), call_data->sample_count * sizeof(int16_t)));
    size_t total_size = 0;
    BOOST_FOREACH(auto& entry, send_buffers) {
      total_size += entry.size();
    }
    auto buffer = (char*)calloc(total_size, 1);
    if (buffer == nullptr) {
      BOOST_LOG_TRIVIAL(error) << "libcallstream: out of memory";
      return;
    }
    auto ptr = (char*)buffer;
    BOOST_FOREACH(auto& entry, send_buffers) {
      memcpy(ptr, (char*)entry.data(), entry.size());
      ptr += entry.size();
    }

    //
    // Destination folder on server is in the format:
    //    [destination specified in config]/Year/Month/Day/Hour
    //
    time_t tt = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    tm local_tm = *localtime(&tt);
    auto year = 1900 + local_tm.tm_year;
    auto month = local_tm.tm_mon + 1;
    auto day = local_tm.tm_mday;
    auto hour = local_tm.tm_hour;
    auto min = local_tm.tm_min;
    auto sec = local_tm.tm_sec;
    //
    // Setup CURL
    //
    try {
      sftp_buffer_info_t buffer_info;
      buffer_info.pointer = (char*)buffer;
      buffer_info.size_left = total_size;
      std::string config_dest = sftp_client_info.dest;
      std::string filename = callstream_archive::unique_name(
        fmt::format("{:04d}-{:02d}-{:02d}-{:02d}{:02d}{:02d}", year, month, day, hour, min, sec));
      std::string destination;
      if (!config_dest.empty()) {
        destination = fmt::format("{}/{}/{}/{}/{}/{}",
          config_dest, year, month, day, hour, filename);
      }
      else {
        destination = fmt::format("{}/{}/{}/{}/{}",
          year, month, day, hour, filename);
      }
      std::string url = fmt::format("sftp://{}:{}@{}/{}",
        sftp_client_info.user , sftp_client_info.password, sftp_client_info.server_address, destination);
      if (sftp_client_info.verbose) {
        curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
      }
      curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
      curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
      curl_easy_setopt(curl, CURLOPT_FTP_CREATE_MISSING_DIRS, (long)CURLFTP_CREATE_DIR_RETRY);
      curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
      curl_easy_setopt(curl, CURLOPT_READFUNCTION, +[](char *ptr, size_t size, size_t nmemb, void* ptrbuffer_info) -> size_t {
        auto info = (sftp_buffer_info_t*)ptrbuffer_info;
        size_t max = size * nmemb;
        if(max < 1) {
          return 0;
        }
        if(info->size_left) {
          size_t copylen = max;
          if(copylen > info->size_left) {
            copylen = info->size_left;
          }
          memcpy(ptr, info->pointer, copylen);
          info->pointer += copylen;
          info->size_left -= copylen;
          return copylen;
        }
        return 0; 
      });
      curl_easy_setopt(curl, CURLOPT_READDATA, &buffer_info);
      curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)total_size);
      auto result = curl_easy_perform(curl);
      if(result != CURLE_OK) {
        BOOST_LOG_TRIVIAL(error) << "libcallstream: CURL failure: " << curl_easy_strerror(result);
      }
      else {
        BOOST_LOG_TRIVIAL(info) << "libcallstream: sent call data (" << total_size << " bytes) to SFTP server";
      }
    }
    catch(...) {
      auto ex = boost::current_exception_diagnostic_information();
      BOOST_LOG_TRIVIAL(info) << "libcallstream: CURL exception" << ex;
    }
    curl_easy_cleanup(curl);
    free(buffer);
  }

  tcp::endpoint clients[6];
  int num_clients;
  sftp_client_info_t sftp_client_info;
};

BOOST_DLL_ALIAS(
    Call_Stream::create, // <-- this function is exported with...
    create_plugin        // <-- ...this alias name
)
