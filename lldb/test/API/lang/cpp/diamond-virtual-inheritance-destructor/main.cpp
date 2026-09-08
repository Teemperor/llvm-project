// A virtual-inheritance diamond where the most-derived class must re-override
// the base's pure virtual. No class declares a destructor, so the derived
// destructors are implicit but still virtual.
struct Trackable {
  virtual ~Trackable() = default;
  virtual int weight() const = 0;
};

struct RecencyTracker : public virtual Trackable {
  int weight() const override { return 1; }
};

struct FrequencyTracker : public virtual Trackable {
  int weight() const override { return 2; }
};

struct ArcPolicy : public RecencyTracker, public FrequencyTracker {
  int weight() const override { return 3; }
};

ArcPolicy g_policy;

void stop() {}

int main() {
  stop(); // break here
  return g_policy.weight();
}
