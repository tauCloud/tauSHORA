#include <string>
#include <vector>
#include <cstdio>
int main() { for(unsigned n=0;n<100000;n++) { std::vector<std::string> v; for (unsigned i=0;i<1000;i++) v.emplace_back(32+i%100,'x'); } puts("PASS allocator probe"); }
