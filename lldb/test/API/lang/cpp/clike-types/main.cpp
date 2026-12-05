namespace ns {
struct S {
  int x;
};
typedef int Int;
inline namespace in {
struct T {
  int y;
};
} // namespace in
} // namespace ns

namespace {
struct Anon {
  int z;
};
} // namespace

ns::S g_s;
ns::Int g_int;
ns::T g_t;
Anon g_anon;

int ns::S::*g_data_member_ptr = &ns::S::x;
const char *ns::S::*g_ptr_member_ptr;
int (ns::S::*g_method_ptr)(int, char);

int main() { return g_s.x + g_int + g_t.y + g_anon.z; }
