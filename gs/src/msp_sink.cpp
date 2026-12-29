#include "msp_sink.h"
#include "mabur/sw_wire.h"

namespace maburgs {

MspSink::MspSink(int symbol_size, int window, EmitFn emit)
    : dec_(mabur::SwConfig{symbol_size, window, 0.0}),
      emit_(std::move(emit)) {}

void MspSink::on_body(const uint8_t* body, size_t len, uint64_t now_ms) {
  mabur::sw::SwHeader h;
  if (!mabur::sw::verify(body, len, &h)) return;
  for (auto& pkt : dec_.add_symbol(body, mabur::sw::kSwHeaderLen + h.symbol_size, now_ms)) {
    emit_(pkt.data(), pkt.size());
    ++snapshots_out_;
  }
}

void MspSink::tick(uint64_t now_ms) {
  dec_.expire_rows_older_than(2000, now_ms);
}

}  // namespace maburgs
