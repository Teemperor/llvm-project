struct VBase {
  virtual ~VBase() {}
  int vbase_value = 1;
};
struct Left : virtual VBase {
  int left_value = 2;
};
struct Right : virtual VBase {
  int right_value = 3;
};
struct Joined : Left, Right {
  int joined_value = 4;
};

int main() {
  Joined joined;
  Right *right = &joined;
  return right->vbase_value; // break here
}
