#include "print_queue.h"

#include <cstring>
#include <new>
#include <utility>

#include "config.h"
#include "logging.h"
#include "mqtt_bridge.h"
#include "targets/target.h"

namespace {

struct PrintJob {
  String id;
  String tag;  // "ql", "zpl", "image", "seiko", "test" -- log prefix only
  std::unique_ptr<uint8_t[]> data;
  size_t len = 0;
  unsigned long queuedMs = 0;
  bool silent = false;  // keep-alive: no MQTT messages, not shown as "printing"
};

// Jobs live in PSRAM-backed heap (decoded bytes, typically 20-80 KB each), so a
// handful is cheap. Beyond this, new jobs are refused instead of piling up
// behind a printer that may be jammed or out of labels.
const size_t kQueueDepth = 4;
// A job that waited this long behind others is dropped rather than printed:
// whoever sent it has most likely given up or re-sent it.
const unsigned long kMaxQueueWaitMs = 120000;

PrintJob queue[kQueueDepth];
size_t head = 0;
size_t count = 0;

bool running = false;
PrintJob current;
unsigned long startedMs = 0;
String lastError;
unsigned long lastActivityMs = 0;  // end of the last job or keep-alive

// Keep-alive (Brother QL over USB only): some printers power themselves off
// after a period with no activity. While idle, every cfg.qlKeepAliveSec this
// sends the printer the invalidate (zero bytes) + ESC @ initialise preamble
// every QL job starts with -- it clears the input buffer and prints/feeds
// nothing -- so models whose idle timer watches USB traffic stay on. It runs
// through the normal non-blocking send path, so a real job arriving at the
// same moment just waits a few milliseconds behind it.
bool keepAliveDue(unsigned long now) {
  if (cfg.qlKeepAliveSec <= 0) return false;
  if (cfg.printerProtocol != "ql" || cfg.printerMethod != "usb_host") return false;
  if (!usbHostTargetReady()) return false;  // printer off/unplugged: nothing to keep awake
  return now - lastActivityMs >= (unsigned long)cfg.qlKeepAliveSec * 1000UL;
}

bool startKeepAlive() {
  const size_t zeros = cfg.qlInvalidateBytes > 0 ? (size_t)cfg.qlInvalidateBytes : 200;
  const size_t len = zeros + 2;
  std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[len]);
  if (!buf) return false;
  memset(buf.get(), 0, zeros);
  buf[zeros] = 0x1B;  // ESC @ -- initialise
  buf[zeros + 1] = 0x40;
  current = PrintJob();
  current.id = "keep-alive";
  current.tag = "keepalive";
  current.data = std::move(buf);
  current.len = len;
  current.silent = true;
  String err;
  if (!targetSendBegin(current.data.get(), current.len, err)) {
    dbgPrintln("[keepalive] not sent: " + err, LogLevel::LOG_WARN);
    current.data.reset();
    lastActivityMs = millis();  // don't retry every loop
    return false;
  }
  running = true;
  startedMs = millis();
  return true;
}

PrintJob popFront() {
  PrintJob j = std::move(queue[head]);
  head = (head + 1) % kQueueDepth;
  count--;
  return j;
}

void finishCurrent(bool ok, const String& err) {
  running = false;
  lastActivityMs = millis();
  const unsigned long ms = lastActivityMs - startedMs;
  if (current.silent) {
    if (ok) dbgPrintln("[keepalive] sent", LogLevel::LOG_DEBUG);
    else dbgPrintln("[keepalive] failed: " + err, LogLevel::LOG_WARN);
    current.data.reset();
    return;
  }
  if (ok) {
    dbgPrintln("[" + current.tag + "] job " + current.id + " done in " + String(ms) + " ms", LogLevel::LOG_INFO);
    publishJobStatus(current.id.c_str(), "done", "sent to printer");
    lastError = "";
  } else {
    dbgPrintln("[" + current.tag + "] job " + current.id + " failed after " + String(ms) + " ms: " + err, LogLevel::LOG_ERROR);
    publishJobStatus(current.id.c_str(), "failed", err.c_str());
    lastError = err;
  }
  current.data.reset();
  current.len = 0;
  if (count > 0) return;  // next job starts right away and publishes "printing" itself
  publishStatus(ok ? "ready" : "error", ok ? "" : err.c_str());
}

void failAllQueued(const String& why) {
  while (count > 0) {
    PrintJob j = popFront();
    publishJobStatus(j.id.c_str(), "failed", why.c_str());
  }
}

}  // namespace

bool printQueueEnqueue(const String& jobId, const String& tag, std::unique_ptr<uint8_t[]> data, size_t len, String& err) {
  if (count >= kQueueDepth) {
    err = "printer busy: " + String(kQueueDepth) + " jobs already waiting, try again shortly";
    return false;
  }
  PrintJob& j = queue[(head + count) % kQueueDepth];
  j.id = jobId;
  j.tag = tag;
  j.data = std::move(data);
  j.len = len;
  j.queuedMs = millis();
  count++;
  const size_t ahead = count - 1 + (running ? 1 : 0);
  dbgPrintln("[queue] " + tag + " job " + jobId + " queued, " + String(len) + " bytes, " + String(ahead) + " ahead", LogLevel::LOG_INFO);
  if (ahead > 0) publishJobStatus(jobId.c_str(), "queued", ("waiting behind " + String(ahead) + " job(s)").c_str());
  return true;
}

void printQueueLoop() {
  if (running) {
    String err;
    const TargetSendState state = targetSendPoll(err);
    if (state == TargetSendState::Running) return;
    finishCurrent(state == TargetSendState::Done, err);
  }

  // The USB host stack can (rarely) end up with a transfer it will never
  // complete or cancel; after that nothing can be sent until a reboot. Fail
  // whatever is waiting with a clear message, then restart. Settings live in
  // NVS, so the board comes back exactly as configured within a few seconds.
  if (targetNeedsReboot()) {
    const String why = "printer USB connection stuck, bridge is rebooting";
    dbgPrintln("[queue] " + why, LogLevel::LOG_ERROR);
    failAllQueued(why);
    publishStatus("error", why.c_str());
    delay(500);  // let the status publish go out
    ESP.restart();
  }

  while (!running && count > 0) {
    current = popFront();
    if (millis() - current.queuedMs > kMaxQueueWaitMs) {
      dbgPrintln("[queue] job " + current.id + " expired after waiting too long", LogLevel::LOG_WARN);
      publishJobStatus(current.id.c_str(), "failed", "expired while waiting in the queue");
      current.data.reset();
      continue;
    }
    publishStatus("printing", "");
    publishJobStatus(current.id.c_str(), "printing", "sending to printer");
    startedMs = millis();
    String err;
    if (!targetSendBegin(current.data.get(), current.len, err)) {
      running = true;  // so finishCurrent() reports it like any other failure
      finishCurrent(false, err);
      continue;
    }
    running = true;
  }

  if (!running && count == 0 && keepAliveDue(millis())) startKeepAlive();
}

bool printQueueBusy() {
  return (running && !current.silent) || count > 0;
}

size_t printQueueWaiting() {
  return count;
}

int printQueueProgressPct() {
  if (!running || current.silent) return -1;
  size_t sent = 0, total = 0;
  targetSendProgress(sent, total);
  if (total == 0) return 0;
  return (int)((sent * 100) / total);
}

const String& printQueueLastError() {
  return lastError;
}
