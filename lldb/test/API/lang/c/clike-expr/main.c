typedef int myint;

enum Color { Red, Green = 5, Blue };

struct Point {
  int x;
  int y;
};

int main(void) {
  myint local_myint = 7;
  enum Color local_color = Green;
  struct Point local_point = {1, 2};
  return local_myint + local_color + local_point.x; // break here
}
