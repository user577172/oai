// SPDX-License-Identifier: LicenseRef-CSSL-1.0
#pragma once
#include <array>
#include "tx8.hpp"
#include <atomic>
#include <pthread.h>
#include <sched.h>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>
#include <stdexcept>
#include <vector>
#include <uhd/usrp/multi_usrp.hpp>
extern "C" void nr_b210_msg4_send_result(unsigned,size_t) __attribute__((weak));
extern "C" int64_t nr_b210_direct4_target(unsigned) __attribute__((weak));
extern "C" int nr_b210_msg4_advance(int64_t,int64_t) __attribute__((weak));
extern "C" bool nr_b210_reserve_msg4_tx(int64_t, int64_t) __attribute__((weak));
extern "C" unsigned nr_b210_current_msg4(void) __attribute__((weak));
extern "C" int64_t nr_b210_rar_reservation(void) __attribute__((weak));
extern "C" bool nr_b210_sending_rar(void) __attribute__((weak));
extern "C" void nr_b210_rar_discarded(void) __attribute__((weak));
extern "C" int nr_b210_tx_key(void) __attribute__((weak));
extern "C" int nr_b210_bcch_tag(void) __attribute__((weak));
extern "C" void nr_b210_bcch_live(int) __attribute__((weak));
// The MAC supplies only scheduled BCCH. SFN is part of the key because PBCH
// encodes the frame number. Never store dedicated/control-plane UE traffic.
extern "C" bool nr_b210_preparing(void) __attribute__((weak));
extern "C" void nr_b210_plan_budget(int64_t) __attribute__((weak));
extern "C" void nr_b210_forget_radio(void *) __attribute__((weak));
extern "C" void nr_b210_store_wave(void *,size_t (*)(void *,int64_t,int64_t,const int32_t *,size_t,int),int64_t,int64_t,const int32_t *,size_t) __attribute__((weak));
class B210Broadcast {
  struct Burst { int tag; std::vector<int32_t> iq; B210TxCache cache{}; };
  const bool pack8;
  using Calendar = std::map<int64_t,Burst>;
  B210RxWindows &time_source;
  const uhd::tx_streamer::sptr tx;
  const int64_t rate, cycle;
  int64_t *const bias;
  Calendar calendar, pending;
  std::mutex mx;
  // The RU can preempt the fair-policy broadcaster on this hardware.
  // Inherit the waiting RU's priority for the duration of a UHD submission.
  class TimedTxMutex {
    pthread_mutex_t native;
   public:
    TimedTxMutex() {
      pthread_mutexattr_t attr;
      if (pthread_mutexattr_init(&attr)) throw std::runtime_error("B210 TX mutex attributes");
      const int pi = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
      int rc = pthread_mutex_init(&native,pi ? nullptr : &attr);
      pthread_mutexattr_destroy(&attr);
      if (!pi && rc) rc = pthread_mutex_init(&native,nullptr);
      if (rc) throw std::runtime_error("B210 TX mutex initialization");
    }
    ~TimedTxMutex() { pthread_mutex_destroy(&native); }
    TimedTxMutex(const TimedTxMutex&) = delete;
    TimedTxMutex& operator=(const TimedTxMutex&) = delete;
    void lock() { if (pthread_mutex_lock(&native)) throw std::runtime_error("B210 TX mutex lock"); }
    void unlock() { pthread_mutex_unlock(&native); }
  } send_mx;
  const bool priority_rar = std::getenv("OAI_B210_PRIORITY_RAR") != nullptr;

  std::atomic<bool> clock_valid{false};
  uint64_t discarded=0, live_writes=0;
  std::vector<bool> keys = std::vector<bool>(1024*20);
  int ssb=0, sib=0;
  bool started=false, disabled=false;
  std::atomic<bool> stopping{false}, failed{false};
  std::thread worker;
  int64_t last_queued_end=0;
  std::atomic<int64_t> last_rar_target{0};
    std::atomic<int64_t> last_msg4_target{0};
    std::atomic<unsigned> last_msg4_rnti{0};
    std::atomic<unsigned> last_msg4_samples{0};
  std::atomic<int64_t> rar_anchor{-1}; // hardware ticks of an actual prepared slot
  const bool ordered_rar = std::getenv("OAI_B210_RA_RECOVERY") != nullptr;
  std::atomic<int> last_rar_key{-1};
  int64_t clock_tick() const { return time_source.hardware_now(); }
  bool near_prepared_rar(int64_t now) const {
      if (!ordered_rar || rate != 15360000) return false;
      const int64_t target = rar_anchor.load(std::memory_order_acquire);
      return target > 0 && now >= target - rate / 100 && now < target + rate / 4000;
    }
    void transmit(int64_t first, int64_t shift) {
    uint64_t sent=0, ack=0, late=0, under=0, short_tx=0, skipped=0;
    try {
      pthread_setname_np(pthread_self(), "b210-bcch");
    const char *priority = std::getenv("OAI_B210_BCCH_PRIO");
    const int prio = std::clamp(priority ? atoi(priority) : 28, 0, 80);
    const char *ahead = std::getenv("OAI_B210_BCCH_LEAD_US");
    const auto ahead_us = std::clamp(ahead ? atoi(ahead) : 16000, 1000, 19000);
    const auto spp = tx->get_max_num_samps();
    fprintf(stderr, "BCCH_CONFIG prepack=%d spp=%zu lead_us=%d prio=%d\n", int(pack8), spp, ahead_us, prio);
    if (std::getenv("OAI_B210_PLAN_RAR")) {
      sched_param param{};
      param.sched_priority = prio;
      const int err = pthread_setschedparam(pthread_self(),prio ? SCHED_RR : SCHED_OTHER,&param);
      if (err) std::cerr << "B210 BCCH scheduler failed: " << err << std::endl;
    }
      cpu_set_t cpus; CPU_ZERO(&cpus); CPU_SET(2,&cpus); pthread_setaffinity_np(pthread_self(),sizeof(cpus),&cpus);
      const int64_t anchor = clock_tick();
      clock_valid.store(true);
      std::cerr<<"B210 BCCH clock="<<anchor<<" first="<<first<<" shift="<<shift<<" cycle="<<cycle<<std::endl;
      int64_t base=first-first%cycle;
      auto it=calendar.lower_bound(first%cycle);
      bool priority_connected = false;
    struct ConnectedBurst { int64_t target = 0; size_t samples = 0; unsigned rnti = 0; };
    std::array<ConnectedBurst, 64> recent{};
    size_t recent_next = 0;
    while (!stopping.load()) {
        if (it==calendar.end()) { base+=cycle; it=calendar.begin(); }
        int64_t target=base+it->first+shift;
        const bool connected = nr_b210_connected_rnti && nr_b210_connected_rnti();
      if (connected != priority_connected) {
        sched_param policy{};
        policy.sched_priority = connected ? 22 : prio;
        const int err = pthread_setschedparam(pthread_self(),policy.sched_priority ? SCHED_RR : SCHED_OTHER,&policy);
        if (err) fprintf(stderr,"CONNECTED_TX priority=%d error=%d\n",policy.sched_priority,err);
        priority_connected = connected;
      }
      bool has_pending = false;
      bool dynamic=false;
        Burst owned;
        { std::lock_guard<std::mutex> lock(mx);
          has_pending = !pending.empty();
        if(has_pending && pending.begin()->first<=target){ target=pending.begin()->first; dynamic=true; }
        }
        int64_t now = clock_tick();
        if(!dynamic && target-now<rate/1000){
          const int64_t next=now+rate/50-shift;
          base=next-next%cycle; it=calendar.lower_bound(next%cycle); ++skipped;
          if(skipped<=3 || skipped%100==0)std::cerr<<"B210 BCCH resync target="<<target<<" now="<<now<<" skipped="<<skipped<<std::endl;
          continue;
        }
        // Fill in chronological order up through a committed connected burst. Do not prequeue
      // later broadcast opportunities beyond it while the MAC is producing the next grant.
      // Keep one SSB period of headroom on the connected link during USB stalls.
      // A queued grant bounds further broadcast lookahead in chronological order.
      const int64_t lead = connected ? (has_pending ? rate / 10 : rate / 40) : rate * ahead_us / 1000000;
        if (target-now>lead) {
          const int64_t us=std::min<int64_t>(1500, (target-now-lead+rate/500)*1000000/rate);
          std::this_thread::sleep_for(std::chrono::microseconds(us)); continue;
        }
        /* The reservation covers the last DL opportunities of an actual RAR.
         * Keep the replay worker off the TX mutex while those opportunities
         * are pending. Recheck under the lock for a newly published grant. */
        if (!connected && !dynamic && (near_prepared_rar(now) || (nr_b210_reserve_msg4_tx && nr_b210_reserve_msg4_tx(target,now)))) {
          std::this_thread::sleep_for(std::chrono::microseconds(800));
          continue;
        }
        std::unique_lock<TimedTxMutex> sending(send_mx);
      now = clock_tick();
        if (!connected && !dynamic && (near_prepared_rar(now) || (rate==15360000 && nr_b210_reserve_msg4_tx && nr_b210_reserve_msg4_tx(target,now)))) {
          sending.unlock();
          std::this_thread::sleep_for(std::chrono::microseconds(200));
          continue;
        }
      if (!connected && !dynamic && ordered_rar) {
        const int64_t anchor = rar_anchor.load(std::memory_order_acquire);
        if (anchor >= 0 && target >= anchor) {
          const int64_t gap = (target - anchor) % (rate / 50); // PRACH opportunity every 20 ms
          const int64_t occasion = target - gap;
          if (gap >= rate / 1000 && gap <= lead && now < occasion + rate / 10000) {
            sending.unlock();
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            continue;
          }
        }
      }
      const int64_t reserved = !connected && priority_rar && nr_b210_rar_reservation ? nr_b210_rar_reservation() : 0;
      if (reserved) {
        const int64_t start = reserved + shift;
        if (target >= start && now < start + rate / 2000) {
          sending.unlock();
          std::this_thread::sleep_for(std::chrono::microseconds(200));
          continue;
        }
      }
      if (dynamic) {
          std::unique_lock<std::mutex> pending_lock(mx);
          auto current = pending.find(target);
          if (current == pending.end()) continue;
          const auto size = current->second.iq.size();
          const int64_t next_tick = target + static_cast<int64_t>(size);
          auto next = pending.find(next_tick);
          // At 30 kHz SCS a full slot can touch the next slot's PDCCH.
          // Allow the producer to enqueue it before committing the EOB.
          const bool full_slot = connected && rate == 15360000 && size == 7680;
          if (full_slot && next == pending.end() && target - now > rate / 60) {
            pending_lock.unlock();
            sending.unlock();
            std::this_thread::sleep_for(std::chrono::microseconds(400));
            continue;
          }
          owned = std::move(current->second);
          pending.erase(current);
          if (full_slot && next != pending.end()) {
            const auto &suffix = next->second.iq;
            owned.iq.insert(owned.iq.end(), suffix.begin(), suffix.end());
            fprintf(stderr, "CONNECTED_TX_JOIN first=%lld first_n=%zu next=%lld next_n=%zu\n",
                    (long long)target, size, (long long)next_tick, suffix.size());
            pending.erase(next);
          }
        }
        const auto &b=dynamic?owned:it->second;
        if (target-now>rate/1500 && target>=last_queued_end) {
          uhd::tx_metadata_t md; md.has_time_spec=true; md.start_of_burst=true; md.end_of_burst=true;
          md.time_spec=uhd::time_spec_t::from_ticks(target,rate);
                const bool first = !sent && !short_tx;
                const auto submit = std::chrono::steady_clock::now();
                const B210TxScope cache(b.cache);
                const auto n = tx->send(b.iq.data(), b.iq.size(), md, 0.05);
                const auto done = std::chrono::steady_clock::now();
                if (n) last_queued_end = target + n;
          if (dynamic && connected && n) {
            recent[recent_next] = {target, n, nr_b210_connected_rnti()};
            recent_next = (recent_next + 1) % recent.size();
          }
                sending.unlock();
                if (n == b.iq.size()) ++sent; else ++short_tx;
                if (sent <= 8 || sent % 128 == 0) {
                  auto us = std::chrono::duration_cast<std::chrono::microseconds>(done - submit).count();
                  fprintf(stderr, "BCCH_TIME tag=%d n=%zu fragments=%zu send_us=%lld remain_us=%lld\n", b.tag, n,
                          (n+spp-1)/spp, (long long)us, (long long)((target-now)*1000000/rate-us));
                }
                if (first) std::cerr << "B210 BCCH submit target=" << target << " now=" << now << std::endl;
                if (dynamic) fprintf(stderr, "RA_TIME uhd_send_us=%lld target=%lld\n",
                                     (long long)std::chrono::duration_cast<std::chrono::microseconds>(submit.time_since_epoch()).count(), (long long)target);
          if(dynamic)std::cerr<<"B210 dynamic TX samples="<<n<<" target="<<target<<" lead_us="<<(target-now)*1000000/rate<<std::endl;
          if(sent<=4 || (sent && sent%128==0))
            std::cerr<<"B210 BCCH TX key="<<((b.tag>>2)-1)<<" kind="<<(b.tag&3)<<" target="<<target<<" lead_us="<<(target-now)*1000000/rate<<" sent="<<sent<<" ack="<<ack<<" late="<<late<<" underflow="<<under<<" short="<<short_tx<<" missed="<<skipped<<std::endl;
            } else {
                const auto queued = last_queued_end;
                sending.unlock();
                ++skipped;
                if (dynamic) std::cerr << "B210 dynamic missed target=" << target << " now=" << now << " queued_end=" << queued << std::endl;
            }
            uhd::async_metadata_t a;
        for(int j=0;j<16 && tx->recv_async_msg(a,0.0);++j) {
          if (connected && a.has_time_spec) {
            const int64_t hw = a.time_spec.to_ticks(rate);
            for (const auto &burst : recent) {
              const int64_t delta = hw - burst.target;
              if (burst.rnti && delta >= -4 && delta <= static_cast<int64_t>(burst.samples) + 4) {
                fprintf(stderr, "CONNECTED_TX_EVENT rnti=%04x target=%lld samples=%zu delta=%lld code=%u\n",
                        burst.rnti, (long long)burst.target, burst.samples, (long long)delta, (unsigned)a.event_code);
                break;
              }
            }
          }
          const int64_t ref = last_rar_target.load(std::memory_order_acquire);
          if (ref && a.has_time_spec) {
            const int64_t hw = a.time_spec.to_ticks(rate);
            const int64_t delta = hw - ref;
            // Report only timestamped events close to this specific RAR burst.
            if (delta >= -rate/2000 && delta <= rate/1000)
              fprintf(stderr,"RAR_TX_EVENT key=%d target=%lld hw=%lld delta_ticks=%lld code=%u\n",
                      last_rar_key.load(),(long long)ref,(long long)hw,(long long)delta,(unsigned)a.event_code);
          }
          const int64_t msg4 = last_msg4_target.load(std::memory_order_acquire);
          if (msg4 && a.has_time_spec) {
            const int64_t delta = a.time_spec.to_ticks(rate) - msg4;
            if (delta >= -rate/2000 && delta <= rate/200) {
              const int64_t end_delta = delta - last_msg4_samples.load(std::memory_order_relaxed);
              fprintf(stderr,"MSG4_TX_EVENT rnti=%04x target=%lld delta_ticks=%lld code=%u near_end=%d\n",
                      last_msg4_rnti.load(std::memory_order_relaxed),(long long)msg4,(long long)delta,(unsigned)a.event_code,
                      int(end_delta >= -4 && end_delta <= 4));
            }
          }
          if(a.event_code==uhd::async_metadata_t::EVENT_CODE_BURST_ACK) ++ack;
          if(a.event_code==uhd::async_metadata_t::EVENT_CODE_TIME_ERROR) ++late;
          if(a.event_code==uhd::async_metadata_t::EVENT_CODE_UNDERFLOW || a.event_code==uhd::async_metadata_t::EVENT_CODE_UNDERFLOW_IN_PACKET) ++under;
        }
        if(!dynamic)++it;
      }
    } catch(const std::exception &e) { failed.store(true); std::cerr<<"B210 BCCH worker: "<<e.what()<<std::endl; }
    nr_b210_bcch_live(0);
    std::cerr<<"B210 BCCH worker stopped sent="<<sent<<" ack="<<ack<<" late="<<late<<" missed="<<skipped<<std::endl;
  }
public:
  B210Broadcast(B210RxWindows &clock, uhd::tx_streamer::sptr t, int64_t fs, int64_t *offset, bool sc8):pack8(sc8),time_source(clock),tx(t),rate(fs),cycle(fs*1024/100),bias(offset) {}
  ~B210Broadcast(){ if (nr_b210_forget_radio) nr_b210_forget_radio(this); stop(); }
  void stop(){ stopping.store(true); if(worker.joinable())worker.join(); }
  bool acquiring() const {
    return clock_valid.load() && !failed.load() && nr_b210_prach_only && nr_b210_prach_only();
  }
  const bool msg4_air_enabled = std::getenv("OAI_B210_MSG4_AIR") != nullptr;
  const bool baseline_queue = std::getenv("OAI_B210_BASELINE_QUEUE") != nullptr;
  int64_t align_rx(int64_t cursor,int64_t shift) const {
    const int64_t pair=rate/50;
        if (nr_b210_connected_rnti && nr_b210_connected_rnti() && nr_b210_connected_window && rate==15360000) {
          const int64_t air = cursor + shift, now = clock_tick();
          if (air < now + rate/500) {
            const int64_t frame=rate/100;
            // Leave processing headroom while returning to the UE before its next SR retry budget expires.
        // A complete USB capture can hold the ACK or SR after a decoded PUSCH.
        // Visit the nearby scheduled slots before realigning to the radio clock.
        if (now - air < rate / 5) {
          const int64_t saved = nr_b210_connected_window(air - rate / 800, air + rate / 160);
          if (time_source.retains_connected_window(saved, air)) {
            static unsigned reports;
            if (reports++ < 24)
              fprintf(stderr, "CONNECTED_RX_RETAIN window=%lld cursor=%lld lag_us=%lld\n",
                      (long long)saved, (long long)air, (long long)((now-air)*1000000/rate));
            return cursor;
          }
        }
                const int64_t lead = 7 * frame;
                int64_t jump=std::min<int64_t>(128 * frame,(now + lead - air + frame-1)/frame*frame);
        // Retain a real RX opportunity within the USB delivery horizon. Old unarmed
        // grants must not pin the RU several seconds behind the B210 indefinitely.
        const int64_t protect = nr_b210_connected_window(std::max(air-rate/200,now-rate/25),air+jump);
        if (protect) jump=std::min(jump,std::max<int64_t>(0,(protect-air-rate/200)/frame)*frame);
        if (jump > 0) {
              static unsigned reports;
              if (reports++ < 24) fprintf(stderr,"CONNECTED_RF_JUMP frames=%lld lag_us=%lld\n",(long long)(jump/frame),(long long)((now-air)*1000000/rate));
              return cursor+jump;
            }
          }
          return cursor;
        }
    if (!acquiring()) {
      time_source.focus_prach(0);
      if (msg4_air_enabled && rate == 15360000 && clock_valid.load() && nr_b210_msg4_advance)
        cursor += INT64_C(153600) * nr_b210_msg4_advance(cursor + shift, clock_tick());
      return cursor;
    }
    const int64_t phase = cursor % pair;
    // A discarded RAR can return the MAC to acquisition just after slot 0.
    // Skip whole 20-ms pairs during the even frame, before the next PRACH is
    // scheduled. Preserve slot phase, the preceding IQ, and odd-frame grants.
    if (std::getenv("OAI_B210_SINGLE_A2") && phase >= pair / 2 - rate / 1000 && phase < pair / 2) return cursor;
    if (phase && (baseline_queue || phase >= pair / 2)) return cursor;
    // Prepare the MAC and RU for an upcoming PRACH occasion. At that occasion
    // copy() waits for the real samples with this exact USRP timestamp.
    const int64_t now=clock_tick()-shift;
    if (phase && cursor >= now) return cursor;
    // Leave enough time for the RU to prepare the next receive window.
    const int64_t ahead = nr_b210_grant_periods && nr_b210_grant_periods() > 0 ? rate / 5 : rate / 8;
    const int64_t future = ((now + ahead) / pair) * pair + phase;
    const int64_t selected = std::max(cursor,future);
    // Odd-frame slot 19 uses the fourth half-frame of this 20-ms pair.
    // Announce the physical RX window before the RU renders any candidate.
    const int64_t base = (selected + shift) / pair * pair;
    time_source.focus_prach(base + 3 * 76800 + 58700);
    return selected;
  }
  bool send_rar(int64_t tick, int64_t target, const int32_t *iq, size_t n,size_t *actual=nullptr,int prepared_key=-1) {
    using namespace std::chrono;
    const auto micros = [] { return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count(); };
    const int64_t submitted = micros();
    const int64_t entry = clock_tick();
    int64_t ready, previous, called = 0, acquired_us = 0;
    size_t sent = 0;
    {
      std::lock_guard<TimedTxMutex> sending(send_mx);
      acquired_us = micros();
      ready = clock_tick();
      previous = last_queued_end;
      if (n && n <= 7680 && target - ready > rate / 10000 && target >= previous) {
        uhd::tx_metadata_t md;
        md.has_time_spec = true;
        md.start_of_burst = md.end_of_burst = true;
        md.time_spec = uhd::time_spec_t::from_ticks(target, rate);
        called = micros();
        try {
          sent = tx->send(iq, n, md, 0.05);
        } catch (const std::exception &e) {
          std::cerr << "B210 RAR send: " << e.what() << std::endl;
        }
        if (sent) {
          last_queued_end = target + sent;
          last_rar_key.store(prepared_key,std::memory_order_relaxed);
          last_rar_target.store(target,std::memory_order_release);
        }
      }
    }
if (sent == n && n) time_source.receive_after_rar(target);
    const int key = prepared_key >= 0 ? prepared_key : (nr_b210_tx_key ? nr_b210_tx_key() : -1);
    fprintf(stderr, "RA_TIME txkey=%d radio_submit_us=%lld tick=%lld target=%lld lead_us=%.0f\n", key,
            (long long)submitted, (long long)tick, (long long)target, (target-entry)*1e6/rate);
    if (called) fprintf(stderr, "RA_TIME uhd_send_us=%lld target=%lld\n", (long long)called, (long long)target);
    const int64_t reserve = nr_b210_rar_reservation ? nr_b210_rar_reservation() : 0;
    fprintf(stderr, "RAR_RADIO key=%d requested=%zu sent=%zu ready_us=%.0f previous_gap_us=%.0f reserve_ticks=%lld\n",
            key, n, sent, (target-ready)*1e6/rate, (target-previous)*1e6/rate, (long long)(reserve ? tick-reserve : -1));
    if (ordered_rar)
      fprintf(stderr, "RAR_ORDER key=%d lock_us=%lld expired=%d overtaken=%d uhd_short=%d\n",prepared_key,
              (long long)(acquired_us-submitted), target-ready<=rate/10000, target<previous, called!=0 && sent!=n);
    if (actual) *actual = sent;
    if (!actual && sent != n && nr_b210_rar_discarded) nr_b210_rar_discarded();
    return true;
  }
  bool consume(int64_t tick, const int32_t *iq, size_t n) {
    const int tag=nr_b210_bcch_tag();
    if(disabled || failed.load())return false;
    if(started){
      if(tag) return true;
      const int64_t target=tick+__atomic_load_n(bias,__ATOMIC_ACQUIRE);
      if (nr_b210_preparing && nr_b210_preparing()) {
        if (nr_b210_plan_budget) nr_b210_plan_budget((target-clock_tick()) * 1000000 / rate);
        if (nr_b210_store_wave && nr_b210_sending_rar && nr_b210_sending_rar()) {
          if (ordered_rar) rar_anchor.store(target, std::memory_order_release);
          nr_b210_store_wave(this, [](void *ptr,int64_t t,int64_t target,const int32_t *data,size_t count,int key) -> size_t {
            size_t actual = 0;
            static_cast<B210Broadcast *>(ptr)->send_rar(t,target,data,count,&actual,key);
            return actual;
          },tick,target,iq,n);
        }
        return true;
      }
      if (priority_rar && nr_b210_sending_rar && nr_b210_sending_rar())
        return send_rar(tick, target, iq, n);
      const unsigned id4 = nr_b210_current_msg4 ? nr_b210_current_msg4() : 0;
            const int64_t expect4 = id4 && nr_b210_direct4_target ? nr_b210_direct4_target(id4) : 0;
            if (expect4) {
                size_t count = 0;
                int64_t at, prev;
        const int64_t entry=clock_tick();
                {
                    std::lock_guard<TimedTxMutex> lock(send_mx);
                    at = clock_tick(); prev = last_queued_end;
                    if (n && n <= 7680 && target == expect4 && target >= prev && target - at > rate/10000) {
                        uhd::tx_metadata_t md;
                        md.has_time_spec = md.start_of_burst = md.end_of_burst = true;
                        md.time_spec = uhd::time_spec_t::from_ticks(target,rate);
                        last_msg4_rnti.store(id4,std::memory_order_relaxed);
            last_msg4_samples.store(n,std::memory_order_relaxed);
            last_msg4_target.store(target,std::memory_order_release);
            try { count = tx->send(iq,n,md,0.05); }
                        catch (const std::exception &e) { std::cerr << "B210 Msg4 TX: " << e.what() << std::endl; }
                        if (count) last_queued_end = target + count;
            else last_msg4_target.store(0,std::memory_order_release);
                    }
                }
                if (nr_b210_msg4_send_result) nr_b210_msg4_send_result(id4,count == n ? count : 0);
        fprintf(stderr,"MSG4_UHD rnti=%04x target=%lld expected=%lld previous_end=%lld now=%lld samples=%zu accepted=%zu lock_us=%lld total_us=%lld\n",
                        id4,(long long)target,(long long)expect4,(long long)prev,(long long)at,n,count,(long long)((at-entry)*1000000/rate),(long long)((clock_tick()-entry)*1000000/rate));
                return true;
            }
            const int64_t now=clock_tick();
      fprintf(stderr,"RA_TIME txkey=%d radio_submit_us=%lld tick=%lld target=%lld lead_us=%.0f\n",nr_b210_tx_key ? nr_b210_tx_key() : -1,(long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(),(long long)tick,(long long)target,(target-now)*1000000.0/rate);
      if (const unsigned rnti = nr_b210_current_msg4 ? nr_b210_current_msg4() : 0)
              fprintf(stderr, "MSG4_RF rnti=%04x target=%lld now=%lld lead_us=%lld samples=%zu late=%d\n",
                      rnti, (long long)target, (long long)now, (long long)((target-now)*1000000/rate), n, target <= now);
            if(++live_writes<=12 || live_writes%128==0)std::cerr<<"B210 dynamic request tick="<<target<<" lead_us="<<(target-now)*1000000/rate<<" n="<<n<<std::endl;
      if (target <= now || n > 7680) {
          if (nr_b210_rar_discarded) nr_b210_rar_discarded();
          ++discarded;
          return true;
        }
      std::lock_guard<std::mutex> lock(mx);
      if(pending.size()<64)pending.emplace(target,Burst{0,std::vector<int32_t>(iq,iq+n)});
      return true;
    }
    if(!tag || !nr_b210_prach_only())return false;
    const int key=(tag>>2)-1;
    if(key<0 || key>=int(keys.size()) || n>7680) { disabled=true;return false; }
    if(keys[key])return true;
    auto [it,inserted]=calendar.emplace(tick%cycle,Burst{tag,std::vector<int32_t>(iq,iq+n)});
    if(!inserted){std::cerr<<"B210 BCCH slot collision"<<std::endl;disabled=true;return false;}
    if (pack8) it->second.cache.build(it->second.iq.data(), it->second.iq.size());
    keys[key]=true;
    ssb+=!!(tag&1); sib+=!!(tag&2);
    if(calendar.size()<=6 || calendar.size()%128==0)
      std::cerr<<"B210 BCCH prepare key="<<key<<" kind="<<(tag&3)<<" ssb="<<ssb<<" sib1="<<sib<<" IQ="<<n<<std::endl;
    if(ssb==512 && sib==512){
      const int64_t quantum=rate/50;
      const int64_t shift=((clock_tick()+rate/4-tick+quantum-1)/quantum)*quantum;
      __atomic_store_n(bias,shift,__ATOMIC_RELEASE); started=true;
      worker=std::thread(&B210Broadcast::transmit,this,tick,shift);
      nr_b210_bcch_live(1);
      std::cerr<<"B210 BCCH calendar armed ssb="<<ssb<<" sib1="<<sib<<" entries="<<calendar.size()<<" shift_ticks="<<shift<<std::endl;
    }
    return true;
  }
};
