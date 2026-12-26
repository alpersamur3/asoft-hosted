// The order of the encoding thread's work of one command buffer. Each calling thread fills a batch of its own and hands it to the
// encoding thread at an encoder's end, a commit, a wait or 64 calls; Metal lets an encoder or a command buffer go from one thread to
// another, and the second thread's batch then went first: an endEncoding ran before its encoder was made ("endEncoding twice", the
// buffer refused and its runtime half freed), and the creation ran later on the freed one (backboardd's SIGSEGV in
// render_command_encoder, kit 66). So a command buffer keeps the stream that queued its last work, and another thread hands that
// stream's batch over before it queues its own. The plain part, host tested (tests/encode_order_test.cc).
#include <atomic>
#include <mutex>

namespace asoft_eo {
// A calling thread's batch not yet handed over, reachable by the other threads under its lock. Never freed (a command buffer may name it
// after its thread has ended): an ended thread's goes to the next new one.
template<class Batch> struct Stream {std::mutex lock;Batch *batch=nullptr;Stream *next=nullptr;};

// The calling thread's stream. Hand moves a batch that holds work to the encoding thread; a thread that ends hands its last one over.
template<class Batch,void (*Hand)(Batch *&)> Stream<Batch> *mine() {
 static std::mutex &pool=*new std::mutex;
 static Stream<Batch> *unused;
 struct Holder {
  Stream<Batch> *s;
  Holder() {
   std::lock_guard<std::mutex> g(pool);
   s=unused;
   if(s)unused=s->next;else s=new Stream<Batch>;
  }
  ~Holder() {
   {std::lock_guard<std::mutex> g(s->lock);Hand(s->batch);}
   std::lock_guard<std::mutex> g(pool);s->next=unused;unused=s;
  }
 };
 static thread_local Holder holder;
 return holder.s;
}

// Before the calling thread (own) queues work of the command buffer whose last work `last` queued.
template<class Batch,void (*Hand)(Batch *&)> void claim(std::atomic<Stream<Batch> *> &last,Stream<Batch> *own) {
 Stream<Batch> *was=last.load(std::memory_order_acquire);
 if(was==own)return;
 if(was){std::lock_guard<std::mutex> g(was->lock);Hand(was->batch);}
 last.store(own,std::memory_order_release);
}
}
