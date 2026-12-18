#include <memory>
// SPDX-License-Identifier: LicenseRef-CSSL-1.0
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>
#include <uhd/usrp/multi_usrp.hpp>
extern "C" void nr_b210_sync_connected_clock(int64_t) __attribute__((weak));
extern "C" unsigned nr_b210_connected_rnti(void) __attribute__((weak));
extern "C" int64_t nr_b210_connected_window(int64_t,int64_t) __attribute__((weak));
extern "C" bool nr_b210_prach_only(void) __attribute__((weak));

// Only this worker accesses the UHD RX stream. The RU looks up IQ by hardware time.
extern "C" bool nr_b210_prefix_predecessor(void) __attribute__((weak));
extern "C" int32_t *nr_b210_prefix_destination(void) __attribute__((weak));
extern "C" void nr_b210_packet_trace(int64_t, int64_t, int64_t, int64_t, int64_t) __attribute__((weak));
extern "C" void nr_b210_prach_slice(int, int) __attribute__((weak));
extern "C" bool nr_b210_is_short_grant(int64_t) __attribute__((weak));
extern "C" bool nr_b210_prepare_short_fft(int64_t,const int32_t *,int) __attribute__((weak));
extern "C" void nr_b210_precompute_msg3_fft(int64_t, const int32_t *) __attribute__((weak));
extern "C" int64_t nr_b210_confirmed_msg3_tick(void) __attribute__((weak));
extern "C" int nr_b210_grant_periods(void) __attribute__((weak));
extern "C" int64_t nr_b210_msg3_window(void) __attribute__((weak));
extern "C" void nr_b210_prach_preview(int64_t, const int32_t *, int) __attribute__((weak));
extern "C" void nr_b210_prach_fragment(int64_t, const int32_t *, int, int) __attribute__((weak));
extern "C" bool nr_b210_plan_wants(int64_t) __attribute__((weak));
class B210RxWindows {
  static int64_t us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  struct Capture { int64_t start = -1; std::vector<int32_t> iq; int64_t first_us=0, last_us=0; int skip=0, end=0; };
  static constexpr int guard = 128;
  uhd::usrp::multi_usrp::sptr usrp;
  uhd::rx_streamer::sptr rx;
  const double rate;
  const int period, offset, length, stride;
  int64_t next_period, published = -1;
  const bool stream_prach = std::getenv("OAI_B210_STREAM_PRACH") && nr_b210_prach_fragment;
  std::atomic<int64_t> fragment_request{-1};
  // The producer only extends a prefix. A worker keeps the bank alive while
  // reading that prefix, including when the next window has already opened.
  using FragmentBank = std::array<int32_t,8192>;
  std::array<std::shared_ptr<FragmentBank>,4> banks;
  std::shared_ptr<FragmentBank> current_bank;
  int64_t fragment_tick = -1;
    int64_t pending_fft_tick = 0;
    const bool early_fft = std::getenv("OAI_B210_EARLY_MSG3_FFT") && nr_b210_precompute_msg3_fft;
  int fragment_count = 0;
  std::array<std::thread,3> fragment_workers;
  const bool drain_fft = early_fft && std::getenv("OAI_B210_MSG4_AIR");
  std::condition_variable fragment_changed;
  std::mutex fragment_mutex;

  void publish_fragment(int64_t tick, const int32_t *samples, int available) {
    std::unique_lock<std::mutex> lock(fragment_mutex);
    if (fragment_tick != tick) {
      current_bank.reset();
      for (const auto &bank : banks) {
        if (bank.use_count() == 1) { current_bank = bank; break; }
      }
      fragment_tick = tick;
      fragment_count = 0;
    }
    if (!current_bank || available <= fragment_count || available > int(current_bank->size())) return;
    const int from = fragment_count;
    // Single writer. The already published prefix remains immutable.
    lock.unlock();
    std::copy(samples + from, samples + available, current_bank->data() + from);
    lock.lock();
    fragment_count = available;
    lock.unlock();
    fragment_changed.notify_all();
  }

  static void window_priority(int priority) {
    if (!std::getenv("OAI_B210_RA_WORKERS")) return;
    sched_param param{};
    param.sched_priority = priority;
    const int err = pthread_setschedparam(pthread_self(), SCHED_RR, &param);
    if (err) fprintf(stderr, "B210 window priority=%d failed rc=%d\n",priority,err);
  }
  void process_fragments(int occasion) {
    const char *names[] = {"prach-ro0", "prach-ro1", "prach-ro2", "msg3-fft"};
    pthread_setname_np(pthread_self(), names[occasion]);
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    if (occasion == 3) CPU_SET(1, &cpus);
    else if (occasion != 1) CPU_SET(2, &cpus);
    if (occasion == 1 || occasion == 2) CPU_SET(3, &cpus);
    pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus);
    int policy;
    sched_param param{};
    if (pthread_getschedparam(pthread_self(), &policy, &param) == 0 &&
        (policy == SCHED_RR || policy == SCHED_FIFO) && param.sched_priority > sched_get_priority_min(policy)) {
      --param.sched_priority; // let USB packet draining and scheduled radio work run first
      pthread_setschedparam(pthread_self(), policy, &param);
    }
    const bool fft_worker = !drain_fft && occasion == 0;
    if (occasion == 0 || occasion == 3) window_priority(20);
    int64_t tick = -1;
    int consumed = 0;
    std::unique_lock<std::mutex> lock(fragment_mutex);
    while (!stopping.load()) {
      fragment_changed.wait_for(lock, std::chrono::milliseconds(100), [&] {
        return stopping.load() || (fft_worker && pending_fft_tick) || (occasion < 3 && fragment_count && (fragment_tick != tick || fragment_count > consumed));
      });
      if (stopping.load()) break;
              if (fft_worker && pending_fft_tick) {
          const int64_t grant = pending_fft_tick;
          pending_fft_tick = 0;
          lock.unlock();
          alignas(32) std::array<int32_t,8704> iq;
          bool complete = false;
          {
            std::lock_guard<std::mutex> ring_lock(mutex);
            const auto &entry = capture_at(grant);
            complete = entry.start == grant && entry.end - entry.skip == int(iq.size());
            if (complete) std::copy_n(entry.iq.data() + entry.skip, iq.size(), iq.data());
          }
          if (complete) nr_b210_precompute_msg3_fft(grant, iq.data());
          lock.lock();
          continue;
        }
        if (occasion == 3 || !fragment_count || (tick == fragment_tick && consumed == fragment_count)) continue;
      auto bank = current_bank;
      tick = fragment_tick;
      consumed = fragment_count;
      lock.unlock();
      nr_b210_prach_fragment(tick, bank->data(), consumed, occasion);
      lock.lock();
    }
  }
  std::vector<Capture> ring;
  Capture held_grant;
  const bool hold_msg3 = std::getenv("OAI_B210_MSG3_HANDOFF") != nullptr;
  // Called with mutex held. A later periodic capture may have the same ring index.
  const Capture &capture_at(int64_t tick) const {
    return held_grant.start == tick ? held_grant : ring[tick / period % ring.size()];
  }
  std::atomic<int64_t> latest_complete{-1};
  unsigned lookup_misses=0;
  std::atomic<bool> stopping{false};
  std::mutex mutex;
  std::condition_variable changed;
  std::thread thread;
  std::atomic<int64_t> device_offset{0};
  int64_t host_ticks(int64_t wall_us) const {
    const int64_t hz = int64_t(rate);
    return wall_us / 1000000 * hz + (wall_us % 1000000) * hz / 1000000;
  }
  // The preceding slot consumes only these samples for timing advance. Make them
  // available immediately, without holding up the RU until slot 19 is complete.
  struct Prefix { int64_t start = -1; int32_t iq[512]; };
  std::vector<Prefix> prefixes = std::vector<Prefix>(256);
  const bool msg3_rx = std::getenv("OAI_B210_MSG3_RX") != nullptr;
  int64_t wanted() const {
    return msg3_rx && stride == 4 && period == 76800 && rate == 15360000 && nr_b210_msg3_window ? nr_b210_msg3_window() : 0;
  }
  bool enabled(int64_t t) const {
    const int64_t target = wanted();
    const int64_t start = t / period * period + offset;
    // Between the preamble and its grant, preserve PRACH and issue the one
    // requested UL window. Do not crowd it with speculative full-band reads.
    if (target && start <= target && start >= target - 9 * period)
      return start == target || (t / period) % stride == stride - 1;
    return stride == 1 || !nr_b210_prach_only || !nr_b210_prach_only() || (t / period) % stride == stride - 1;
  }
  struct RxCommand { int64_t start; int skip, end; int64_t packet_due_us, issued_us, clock_rtt_us; };
  std::mutex command_mutex;
  std::condition_variable command_changed;
  std::deque<RxCommand> commands;
  // This profile uses PRACH in the last 30-kHz slot of the odd frame.
  // Keep 512 earlier samples for the RU timing advance and CP handling.
  const bool single_a2 = std::getenv("OAI_B210_SINGLE_A2") != nullptr;
  bool bounded() const {
    return single_a2 && nr_b210_prach_slice && period == 76800 && offset == 58700 && stride == 2 && rate == 15360000;
  }
  int prach_skip() const {
    if (bounded()) return length - 7680 + 4096;
    return period == 76800 && offset == 58700 && stride == 4 && rate == 15360000
               ? std::max(0, length - 7680 - 512) : 0;
  }
  std::atomic<int64_t> focus_start{0};
  std::mutex issue_mutex;
  std::atomic<int64_t> newest_issued{-1};
  void enqueue(int64_t sync_us, int64_t sync_tick, int64_t sync_rtt, int64_t priority) {
    if (!priority) while (!enabled(next_period)) next_period += period;
    const int64_t t = priority ? priority : next_period + offset;
    next_period = std::max(next_period, t - offset + period);
    const bool grant = priority != 0 || t == wanted();
    if (dispatch(t, grant, sync_us, sync_tick, sync_rtt) && !grant && msg3_rx && stride == 4
        && period == 76800 && rate == 15360000 && offset == 58700 && nr_b210_grant_periods && t == focus_start.load()) {
      // UHD requires monotonic timed commands. Queue the learned Msg3 slot
      // before the next PRACH command can pass it. Only capture RX samples.
      const int periods = nr_b210_grant_periods();
      if (periods > 0 && periods < stride)
        dispatch(t + periods * period, true, sync_us, sync_tick, sync_rtt);
    }
  }
  bool dispatch(int64_t t, bool grant, int64_t sync_us, int64_t sync_tick, int64_t sync_rtt, bool feedback = false) {
    std::lock_guard<std::mutex> serial(issue_mutex);
    if (stopping.load() || t <= newest_issued.load()) return false;
    if (grant && t + 8 * 7680 - offset - 512 - guard - hardware_now() < rate / 1000) return false;
    uhd::stream_cmd_t cmd(uhd::stream_cmd_t::STREAM_MODE_NUM_SAMPS_AND_DONE);
    cmd.stream_now = false;
    const int skip = feedback ? length - 8192 : grant ? 8 * 7680 - offset - 512 : !(nr_b210_connected_rnti && nr_b210_connected_rnti()) && nr_b210_prach_only && nr_b210_prach_only() ? prach_skip() : 0;
    const int end = grant ? skip + 8704 : skip && bounded() ? length - 7680 + 7168 : length;
    cmd.num_samps = end - skip + 2 * guard;
    cmd.time_spec = uhd::time_spec_t::from_ticks(t + skip - guard, rate);
    rx->issue_stream_cmd(cmd);
    if (grant) fprintf(stderr, "GRANT_CMD start=%lld nsamp=%d lead_us=%.0f\n", (long long)t, end-skip, (t-hardware_now())*1e6/rate);
    newest_issued.store(t);
    {
      std::lock_guard<std::mutex> lock(command_mutex);
      commands.push_back({t, skip, end, sync_us + int64_t((t + skip - sync_tick) * 1e6 / rate), us(), sync_rtt});
    }
    command_changed.notify_all();
    return true;
  }
  // UHD control transactions can block on USB. Keep them off the packet drain path.
  int64_t urgent_target = 0, urgent_publish = 0;
  void issue_grants() {
    pthread_setname_np(pthread_self(), "b210-msg3-cmd");
    while (!stopping.load()) {
      int64_t target, published_at;
      {
        std::unique_lock<std::mutex> lock(command_mutex);
        command_changed.wait(lock, [&]{ return stopping.load() || urgent_target != 0; });
        if (stopping.load()) return;
        target = urgent_target;
        published_at = urgent_publish;
        urgent_target = 0;
      }
      const int64_t before = us(), now = hardware_now(), previous = newest_issued.load();
      try {
        const bool queued = dispatch(target, true, before, now, 0);
        // A real RAR established the Msg3 capture. In the 30 kHz short-Msg4
        // profile, the last UL slot for K1=4 is 13 five-ms periods later.
        if (std::getenv("OAI_B210_MSG4_K1_4") && (queued || previous == target)) {
          const int64_t feedback = target + 13 * period;
          const bool armed = dispatch(feedback,false,before,now,0,true);
          fprintf(stderr,"MSG4_RX_ARM msg3=%lld window=%lld queued=%d\n",(long long)target,(long long)feedback,armed);
        }
        fprintf(stderr, "GRANT_ASYNC target=%lld prev=%lld wake_us=%lld lead_us=%.0f service_us=%lld queued=%d\n",
                (long long)target, (long long)previous, (long long)(before-published_at), (target-now)*1e6/rate,
                (long long)(us()-before), queued);
      } catch (const std::exception &e) {
        std::cerr << "B210 Msg3 receive command failed: " << e.what() << std::endl;
      }
    }
  }
  void issue_windows() {
    pthread_setname_np(pthread_self(), "b210-rx-cmd");
    window_priority(12);
    int64_t sync_us = 0, sync_tick = 0, sync_rtt = 0, last_probe = 0;
    int64_t observed_target = 0, last_issued = -1;
    try {
      while (!stopping.load()) {
        {
          std::unique_lock<std::mutex> lock(command_mutex);
          command_changed.wait_for(lock, std::chrono::milliseconds(1), [&] { return stopping.load() || commands.size() < 4; });
          if (commands.size() >= 4 && wanted() == observed_target && !stopping.load()) continue;
          if (stopping.load()) return;
        }
        if (!last_probe || (us() - last_probe > 1000000 && wanted() == observed_target)) {
          const int64_t before = us();
          const auto tick = usrp->get_time_now().to_ticks(rate);
          last_probe = us();
          const auto rtt = last_probe - before;
          // A long USB round trip makes its midpoint a poor time reference.
          // Age the earlier measurement's uncertainty by 100 ppm either way.
          if (!sync_us || rtt <= sync_rtt + (last_probe-sync_us)/5000) {
            sync_us = before + rtt/2;
            sync_rtt = rtt;
            sync_tick = tick;
            const int64_t offset = tick - host_ticks(sync_us);
            device_offset.store(offset, std::memory_order_release);
            if (rate == 15360000 && nr_b210_sync_connected_clock && std::getenv("OAI_B210_DATA_WINDOWS"))
              nr_b210_sync_connected_clock(offset);
          }
        }
        const int64_t now = sync_tick + int64_t((us() - sync_us) * rate / 1e6);
        int64_t floor = (now / period + 2) * period;
        if (nr_b210_connected_rnti && nr_b210_connected_rnti() && nr_b210_connected_window) {
          const int64_t low = std::max(newest_issued.load(),now + int64_t(rate/1000));
          const int64_t window = nr_b210_connected_window(low,now + int64_t(rate/20));
          if (window) {
            const bool queued=dispatch(window,false,sync_us,sync_tick,sync_rtt);
            static unsigned reports;
            if (reports++ < 32) fprintf(stderr,"CONNECTED_RX_ARM window=%lld lead_us=%lld queued=%d\n",(long long)window,(long long)((window-now)*1000000/rate),queued);
          } else std::this_thread::sleep_for(std::chrono::milliseconds(1));
          continue;
        }
        int64_t target = wanted();
        int64_t priority = 0;
        if (target && target != observed_target) {
          observed_target = target;
          if (target > last_issued && target + (8*7680-offset-512) > now + rate/1000) priority = target;
          fprintf(stderr,"GRANT_PLAN target=%lld hw=%lld last_issued=%lld cursor=%lld priority=%d\n",(long long)target,(long long)now,(long long)last_issued,(long long)next_period,priority!=0);
        }
        if (target > now + rate / 1000 && target-offset >= next_period)
          floor = std::min(floor, target-offset);
        next_period = std::max(next_period, floor);
        // A queue of four sparse PRACH commands spans 80 ms. Keep the next
        // period uncommitted until it falls inside the planning horizon so
        // a newly detected preamble can open an earlier Msg3 receive window.
        if (!priority && msg3_rx && stride == 4 && period == 76800 && rate == 15360000) {
          int64_t candidate = next_period;
          while (!enabled(candidate)) candidate += period;
          const auto focus = focus_start.load(std::memory_order_acquire);
          if (focus && candidate + offset != focus) {
            if (candidate + offset < focus) next_period = focus - offset;
            else std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
          }
          if (candidate + offset > now + 5 * period) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
          }
        }
        enqueue(sync_us, sync_tick, sync_rtt, priority);
        last_issued = newest_issued.load();
      }
    } catch (const std::exception& e) {
      std::cerr << "B210 RX command worker stopped: " << e.what() << std::endl;
      { std::lock_guard<std::mutex> lock(command_mutex); stopping.store(true); }
      command_changed.notify_all();
      changed.notify_all();
    }
  }
  void run() {
    pthread_setname_np(pthread_self(),"b210-rx");
    if (std::getenv("OAI_B210_PLAN_RAR")) {
      sched_param param{};
      const int err = pthread_setschedparam(pthread_self(),SCHED_OTHER,&param);
      if (err) std::cerr << "B210 fair scheduler failed: " << err << std::endl;
    }
    cpu_set_t cores; CPU_ZERO(&cores); CPU_SET(1,&cores); CPU_SET(3,&cores);
    pthread_setaffinity_np(pthread_self(),sizeof(cores),&cores);

    std::vector<int32_t> raw(length + 2 * guard), samples(length);
    int64_t raw_time = 0, packet_us = 0;
    int raw_pos = 0, raw_left = 0;
    uint64_t attempts = 0, complete = 0;
    std::thread issuer(&B210RxWindows::issue_windows, this);
    std::thread grants;
    if (msg3_rx) grants = std::thread(&B210RxWindows::issue_grants, this);
    window_priority(30);
    while (!stopping.load()) {
      try {
        RxCommand command;
        {
          std::unique_lock<std::mutex> lock(command_mutex);
          command_changed.wait(lock, [&] { return stopping.load() || !commands.empty(); });
          if (stopping.load()) break;
          command = commands.front();
          commands.pop_front();
        }
        command_changed.notify_one();
        const auto start = command.start;
        const int64_t drain_us = us();
        int md_error = 0;
      bool short_ready = false;
        int count = command.skip; int64_t first_us=0,last_us=0;
        while (count < command.end && !stopping.load()) {
          if (!raw_left) {
            uhd::rx_metadata_t md;
            // A future timed burst is allowed to take longer than one window period.
            const double timeout = std::clamp((command.packet_due_us + 25000 - us()) / 1e6, 0.002, 1.3);
            raw_left = rx->recv(raw.data(), raw.size(), md, timeout, true);
            packet_us=us();
            md_error = (int)md.error_code;
          if (md.error_code != uhd::rx_metadata_t::ERROR_CODE_NONE || !md.has_time_spec || !raw_left) {
              raw_left = 0;
              break;
            }
            raw_time = md.time_spec.to_ticks(rate);
            raw_pos = 0;
          }
          const int64_t want = start + count;
          if (raw_time > want) break;
          const int drop = std::min<int64_t>(want - raw_time, raw_left);
          raw_time += drop; raw_pos += drop; raw_left -= drop;
          const int n = std::min(command.end - count, raw_left);
          if (n && !first_us) first_us=packet_us;
          if (n) last_us=packet_us;
          if (n) std::memcpy(samples.data() + count, raw.data() + raw_pos, n * sizeof(int32_t));
          if (!short_ready && drain_fft && command.end - command.skip == 8704 && nr_b210_is_short_grant &&
              nr_b210_is_short_grant(start) && nr_b210_prepare_short_fft)
            short_ready = nr_b210_prepare_short_fft(start,samples.data()+command.skip,count+n-command.skip);
          const bool planned = nr_b210_plan_wants && nr_b210_plan_wants(start);
        if (stream_prach && n && (planned || start == fragment_request.load(std::memory_order_relaxed))
              && command.end == length && command.skip == length-8192) {
            if (planned && nr_b210_prach_preview)
                nr_b210_prach_preview(start, samples.data() + command.skip, count + n - command.skip);
          publish_fragment(start, samples.data() + command.skip, count + n - command.skip);
          }
          if (command.end == length && command.skip && count < command.skip + 512 && count + n >= command.skip + 512) {
            {
              std::lock_guard<std::mutex> lock(mutex);
              auto &prefix = prefixes[start / period % prefixes.size()];
              std::memcpy(prefix.iq, samples.data() + command.skip, sizeof(prefix.iq));
              prefix.start = start;
            }
            changed.notify_all();
          }
          count += n; raw_time += n; raw_pos += n; raw_left -= n;
        }
        if (stopping.load()) break;
        const int32_t *grant_iq = nullptr;
        {
          std::lock_guard<std::mutex> lock(mutex);

if (count == command.end) {
            const bool keep = hold_msg3 && command.end - command.skip == 8704 &&
              (start == wanted() || (nr_b210_confirmed_msg3_tick && start == nr_b210_confirmed_msg3_tick()));
          auto &entry = keep ? held_grant : ring[(start / period) % ring.size()];
            entry.iq.swap(samples);
            entry.start = start; entry.skip=command.skip; entry.end=command.end; entry.first_us=first_us; entry.last_us=last_us;
          latest_complete.store(start, std::memory_order_release);
              if (stream_prach && early_fft && entry.end - entry.skip == 8704
                  && nr_b210_confirmed_msg3_tick && nr_b210_confirmed_msg3_tick() == start) {
                if (drain_fft) {
                  // The packet drain is the only writer and owns this storage until its next iteration.
                  grant_iq = entry.iq.data() + entry.skip;
                } else {
                  std::lock_guard<std::mutex> fragment_lock(fragment_mutex);
                  pending_fft_tick = start;
                  fragment_changed.notify_all();
                }
              }
            ++complete;
            if (complete%128 == 1) {
              fprintf(stderr,"RX_CLOCK tick=%lld samples=%d first_lag_us=%lld clock_rtt_us=%lld issue_lead_us=%lld drain_lead_us=%lld\n", (long long)start,command.end-command.skip,(long long)(first_us-command.packet_due_us),(long long)command.clock_rtt_us,(long long)(command.packet_due_us-command.issued_us),(long long)(command.packet_due_us-drain_us));
            }
          }
          published = start;
        }
        changed.notify_all();
      if (grant_iq && !short_ready) nr_b210_precompute_msg3_fft(start,grant_iq);
        if (command.end - command.skip == 8704) fprintf(stderr,"GRANT_DRAIN start=%lld skip=%d end=%d count=%d md=%d raw_tick=%lld first_us=%lld last_us=%lld\n",(long long)start,command.skip,command.end,count,md_error,(long long)raw_time,(long long)first_us,(long long)last_us);
        if (++attempts == 1 || attempts % 100 == 0)
          std::cerr << "B210 hardware RX windows=" << attempts << " complete=" << complete << " missed=" << attempts-complete << std::endl;
      } catch (const std::exception &e) {
      std::cerr << "B210 window receiver stopped: " << e.what() << std::endl;
        { std::lock_guard<std::mutex> lock(command_mutex); stopping.store(true); }
      }
    }
    command_changed.notify_all();
    issuer.join();
    if (grants.joinable()) grants.join();
    changed.notify_all();
  }
public:
  void focus_prach(int64_t start) {
    if (nr_b210_grant_periods && nr_b210_grant_periods() > 0 && stride == 4 && period == 76800 && rate == 15360000)
      focus_start.store(start, std::memory_order_release);
  }

  B210RxWindows(uhd::usrp::multi_usrp::sptr u, uhd::rx_streamer::sptr r, double fs, int p, int o, int n, int64_t epoch, int64_t offset_ticks, int64_t wall_us)
      : usrp(u), rx(r), rate(fs), period(p), offset(o), length(p-o), stride(n), next_period(epoch), ring(256) {
    device_offset.store(offset_ticks - host_ticks(wall_us));
    for (auto &entry : ring) entry.iq.resize(length);
    if (hold_msg3) held_grant.iq.resize(length);
    if (stream_prach) {
      for (auto &bank : banks) bank = std::make_shared<FragmentBank>();
      for (int oc = 0; oc < 3; ++oc)
        fragment_workers[oc] = std::thread(&B210RxWindows::process_fragments,this,oc);
    }
    thread = std::thread(&B210RxWindows::run, this);
  }
  ~B210RxWindows() { { std::lock_guard<std::mutex> lock(command_mutex); stopping.store(true); } command_changed.notify_all(); changed.notify_all(); fragment_changed.notify_all(); if (thread.joinable()) thread.join(); for (auto &w : fragment_workers) if (w.joinable()) w.join(); }
  void receive_after_rar(int64_t tx_target) {
    if (!msg3_rx || stride != 4 || period != 76800 || rate != 15360000) return;
    const int64_t target = wanted();
    if (!target || target != (tx_target + 11 * 7680) / period * period + offset) return;
    {
      std::lock_guard<std::mutex> lock(command_mutex);
      urgent_target = target;
      urgent_publish = us();
    }
    command_changed.notify_all();
  }
  bool retains_connected_window(int64_t start, int64_t cursor) {
    if (start <= 0 || start + length <= cursor)
      return false;
    std::lock_guard<std::mutex> lock(mutex);
    const auto &entry = ring[start / period % ring.size()];
    return entry.start == start && entry.skip == 0 && entry.end == length;
  }
  int64_t hardware_now() const {
    return host_ticks(us()) + device_offset.load(std::memory_order_acquire);
  }
  int copy_feedback(int64_t at, int n, int32_t *dst, int32_t *prefix, bool connected = false, int first_symbol = 0) {
      if (n != 7680 || rate != 15360000 || period != 76800) return 0;
      const int64_t start = at / period * period + offset;
      const int pos = int(at - start);
      std::unique_lock<std::mutex> lock(mutex);
      auto &entry = ring[start / period % ring.size()];
      const int wait_ms = connected ? std::clamp<int64_t>((at - hardware_now()) * 1000 / rate + 60,60,600) : 60;
    // Expired connected grants without a retained capture can never be issued retroactively.
    // Always inspect the ring first so a late consumer can still deliver actual stored IQ.
    if (!connected || entry.start == start || start + period + rate / 25 >= hardware_now()) {
      changed.wait_for(lock,std::chrono::milliseconds(wait_ms),[&]{return entry.start == start || published >= start || stopping.load();});
    }
      const bool full = entry.start == start && pos >= entry.skip + 512 && pos + n <= entry.end;
      const bool covered = full || (connected && first_symbol >= 10 && entry.start == start && pos + first_symbol * 548 - 512 >= entry.skip && pos + n <= entry.end);
      if (covered) {
        const int lo = std::max(0,entry.skip-pos);
        std::fill_n(dst,lo,0);
        std::memcpy(dst+lo,entry.iq.data()+pos+lo,(n-lo)*sizeof(*dst));
        if (prefix && full) std::memcpy(prefix,entry.iq.data()+pos-512,512*sizeof(*prefix));
        else if (prefix) std::fill_n(prefix,512,0);
      }
      const auto stored = entry.start;
      const int skip = entry.skip, end = entry.end;
      lock.unlock();
      fprintf(stderr,"%s sample=%lld window=%lld stored=%lld skip=%d end=%d full=%d covered=%d\n",connected ? "CONNECTED_RX_IQ" : "MSG4_RX_IQ",
              (long long)at,(long long)start,(long long)stored,skip,end,int(full),int(covered));
      return covered ? n : 0;
    }
    int64_t latest() const { return latest_complete.load(std::memory_order_acquire); }
  int64_t deferred_prefix = -1; // accessed only by the RU reader
  int copy(int64_t at, int n, int32_t *dest, bool ahead) {
    const int64_t request_us = us();
    const int64_t start = at - at % period + offset;
    std::unique_lock<std::mutex> lock(mutex);
    const auto &saved = capture_at(start);
    const bool saved_grant = saved.start == start && saved.end - saved.skip == 8704;
    const bool grant = saved_grant || start == wanted();
    if (!grant && (!enabled(start) || (ahead && at+n <= start+prach_skip()))) return -1;
    const int skip = prach_skip();
    const bool prefix_read = !grant && !bounded() && ahead && skip > 0 && at <= start + skip && at+n == start+skip+512;
    if (prefix_read && nr_b210_prefix_predecessor && nr_b210_prefix_predecessor()
        && nr_b210_prefix_destination) {
      if (stream_prach) fragment_request.store(start, std::memory_order_relaxed);
      deferred_prefix = start;
      return -1; // unused slot 18; receive and install its real tail with slot 19
    }
    const auto &early = prefixes[start / period % prefixes.size()];
    if (prefix_read) {
      changed.wait_for(lock, std::chrono::milliseconds(220), [&] {
        return early.start == start || published >= start || stopping.load();
      });
      if (early.start == start) {
        std::fill_n(dest,n-512,0);
        std::memcpy(dest+n-512,early.iq,sizeof(early.iq));
        return 512;
      }
    }
    if (stream_prach && ahead && !grant && !prefix_read && stride == 4 && period == 76800 && rate == 15360000
        && skip == length-8192 && n == 7680 && at == start+length-7680 && published < start) {
      fragment_request.store(start, std::memory_order_relaxed);
            changed.wait_for(lock,std::chrono::milliseconds(220), [&] {return published >= start || stopping.load();});
fragment_request.store(-1, std::memory_order_relaxed);
    } else if (!prefix_read && published < start)
      changed.wait_for(lock, std::chrono::milliseconds(ahead ? 220 : 8), [&]{ return published >= start || stopping.load(); });
    const auto &entry = capture_at(start);

    if (grant && n == 7680) fprintf(stderr,"GRANT_READ start=%lld at=%lld n=%d published=%lld entry=%lld skip=%d end=%d now=%lld\n",(long long)start,(long long)at,n,(long long)published,(long long)entry.start,entry.skip,entry.end,(long long)hardware_now());
    if (entry.start != start) {
      if (++lookup_misses == 1 || lookup_misses % 128 == 0)
        std::cerr<<"B210 RX lookup want="<<start<<" published="<<published<<" completed="<<latest()<<" gap_us="<<(start-published)*1000000/rate<<std::endl;
      return 0;
    }
    if (entry.end-entry.skip == 8704 && entry.skip == 8*7680-offset-512) {
        if (n == 7680 && at == start + entry.skip + 512) {
          int32_t *prefix = nr_b210_prefix_destination ? nr_b210_prefix_destination() : nullptr;
          if (prefix) std::memcpy(prefix, entry.iq.data()+entry.skip, 512 * sizeof(*prefix));
          static int64_t last_saved = -1;
          static unsigned saved;
          if ((!std::getenv("OAI_B210_MSG3_HANDOFF") || std::getenv("OAI_B210_DUMP_MSG3_IQ")) && saved < 8 && start != last_saved && nr_b210_confirmed_msg3_tick && nr_b210_confirmed_msg3_tick() == start) {
            ++saved; last_saved = start;
            std::vector<int32_t> capture(entry.iq.begin()+entry.skip,entry.iq.begin()+entry.end);
            std::thread([start, data=std::move(capture)]() {
              char path[96]; snprintf(path,sizeof(path),"/tmp/b210-msg3-%lld.iq",(long long)start);
              if (FILE *out = fopen(path,"wb")) { fwrite(data.data(),sizeof(int32_t),data.size(),out); fclose(out); }
            }).detach();
          }
        }
      const int lo = std::max<int64_t>(0, start + entry.skip - at);
      const int hi = std::min<int64_t>(n, start + entry.end - at);
      if (hi <= lo) return 0;
      std::fill_n(dest, lo, 0);
      std::memcpy(dest + lo, entry.iq.data() + (at - start) + lo, (hi - lo) * sizeof(*dest));
      std::fill(dest + hi, dest + n, 0);
      return hi - lo;
    }
    if (entry.end < length) {
      if (!ahead || at != start + length - 7680 || n != 7680) return -1;
      const int begin = start + entry.skip - at, end = start + entry.end - at;
      std::fill_n(dest, n, 0);
      std::memcpy(dest + begin, entry.iq.data() + entry.skip, (end - begin) * sizeof(*dest));
      nr_b210_prach_slice(begin, end);
      if (nr_b210_packet_trace) nr_b210_packet_trace(start, entry.first_us, entry.last_us, request_us, us());
      return end - begin;
    }
    if (start == deferred_prefix && at == start + skip + 512) {
      int32_t *prefix = nr_b210_prefix_destination();
      deferred_prefix = -1;
      if (!prefix || entry.skip > skip) return 0;
      std::memcpy(prefix, entry.iq.data()+skip, 512 * sizeof(*prefix));
    }
    const int prefix=std::max<int64_t>(0,std::min<int64_t>(n,start+entry.skip-at));
    std::fill_n(dest,prefix,0);
    std::memcpy(dest+prefix,entry.iq.data()+(at-start)+prefix,sizeof(int32_t)*(n-prefix));
    if (nr_b210_packet_trace) nr_b210_packet_trace(start,entry.first_us,entry.last_us,request_us,us());
    return n-prefix;
  }
};
