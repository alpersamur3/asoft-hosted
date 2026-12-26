// Host test of EncodeOrder.inc: the work of one command buffer runs in the order it was queued, whichever threads queued it.
#include "../EncodeOrder.inc"
#include <assert.h>
#include <stdio.h>
#include <deque>
#include <string>
#include <thread>
#include <vector>

struct Batch {std::string calls;};
static std::mutex gQueueLock;
static std::deque<Batch *> gQueue;   // what the encoding thread runs, in this order
static void hand(Batch *&batch) {
 if(!batch || batch->calls.empty())return;
 std::lock_guard<std::mutex> g(gQueueLock);gQueue.push_back(batch);batch=nullptr;
}
typedef asoft_eo::Stream<Batch> Stream;
typedef std::atomic<Stream *> Buffer;   // a command buffer's last stream
static Stream *own() {return asoft_eo::mine<Batch,hand>();}
static void queue(Buffer &cb,char call) {
 Stream *s=own();
 asoft_eo::claim<Batch,hand>(cb,s);
 std::lock_guard<std::mutex> g(s->lock);
 if(!s->batch)s->batch=new Batch;
 s->batch->calls+=call;
}
static void flush() {Stream *s=own();std::lock_guard<std::mutex> g(s->lock);hand(s->batch);}
static std::string ran() {
 std::string all;
 for(Batch *b:gQueue){all+=b->calls;delete b;}
 gQueue.clear();return all;
}
// Runs f on a thread of its own that stays alive (its batch unflushed) until release().
struct Other {
 std::atomic<bool> done{false},go{false};std::thread t;
 template<class F> explicit Other(F f):t([this,f]{f();done=true;while(!go)std::this_thread::yield();}){while(!done)std::this_thread::yield();}
 void release(){go=true;t.join();}
};

int main() {
 {   // the crash: an encoder made on one thread (M, not flushed), ended on another (E) that commits (C)
  Buffer cb{nullptr};
  Other a([&]{queue(cb,'M');});
  queue(cb,'E');flush();queue(cb,'C');flush();
  a.release();
  const std::string got=ran();
  if(got!="MEC"){fprintf(stderr,"encode order: %s, not MEC\n",got.c_str());return 1;}
 }
 {   // and back again, several handoffs, none of them flushed by the thread itself
  Buffer cb{nullptr};
  queue(cb,'1');
  Other a([&]{queue(cb,'2');});
  queue(cb,'3');
  Other b([&]{queue(cb,'4');});
  queue(cb,'5');flush();
  a.release();b.release();
  assert(ran()=="12345");
 }
 {   // two command buffers in one thread's batch stay in their order; another's buffer costs nothing
  Buffer one{nullptr},two{nullptr};
  queue(one,'a');queue(two,'b');queue(one,'c');
  assert(gQueue.empty());   // one thread: nothing is handed over early
  Other t([&]{queue(one,'d');flush();});
  t.release();
  assert(ran()=="abcd");
 }
 {   // a thread that ends hands its batch over, and its stream goes to the next one
  Buffer cb{nullptr};
  Stream *first=nullptr,*second=nullptr;
  std::thread([&]{first=own();queue(cb,'x');}).join();
  std::thread([&]{second=own();queue(cb,'y');}).join();
  assert(first==second);
  assert(ran()=="xy");
 }
 {   // many threads taking turns on one buffer
  Buffer cb{nullptr};std::mutex turn;std::string want;int n=0;
  std::vector<std::thread> threads;
  for(int i=0;i<8;i++)threads.emplace_back([&]{
   for(int k=0;k<2000;k++){
    std::lock_guard<std::mutex> g(turn);
    const char c=(char)('a'+n++%26);want+=c;queue(cb,c);
    if(k%37==0)flush();
   }
  });
  for(auto &t:threads)t.join();
  flush();
  assert(ran()==want);
 }
 puts("encode order: ok");
 return 0;
}
