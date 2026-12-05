typedef int myint;

enum Color { Red, Green = 5, Blue };

int main(void) {
  myint local_myint = 7;
  enum Color local_color = Green;
  return local_myint + local_color; // break here
}
