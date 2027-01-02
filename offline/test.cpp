#include "core.hpp"
#include <iostream>
#include <thread>
using namespace ebc;
void check(bool x) {
  if (!x)
    throw std::runtime_error("native invariant");
}
int main() {
  Queue q(8);
  Ref b = std::make_shared<Block>(Block{1, 2, std::vector<Event>(8)});
  check(q.push(b) && !q.push(b) && q.pop() == b && !q.pop());
  std::thread producer([&] {
    for (unsigned i = 0; i < 100000; i++) {
      Ref v = std::make_shared<Block>(Block{0, i, {{i, 1, 1, 1}}});
      while (!q.push(v))
        std::this_thread::yield();
    }
  });
  for (unsigned i = 0; i < 100000;) {
    if (auto v = q.pop()) {
      check(v->first == i++);
    }
  }
  producer.join();
  check(q.size() == 0);
  Surface s(16, 16, 1, 10, 1, 1);
  check(!s.accept(0, 0, 0, 1) && !s.accept(0, 0, 0, 1) &&
        s.accept(10, 0, 1, 1) && !s.accept(21, 0, 0, 1));
  PID p(1, .1, 0, .1, 0, 20, 2);
  for (int j = 0; j < 1000; j++)
    check(p.update(100, 1, 1, 20, false).i == 0);
  check(p.update(0, 1, 1, 20, false).bias == 18);
  std::cout << "native tests passed\n";
}
