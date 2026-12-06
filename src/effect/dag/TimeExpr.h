// TimeExpr.h
// Small parser/evaluator for DAG node `enable` expressions.
//
// Supported grammar (relative stream time t, in seconds):
//   always
//   none
//   between(t,a,b)   a <= t <= b
//   after(t,a)       t >= a
//   before(t,a)      t <  a
//   period(t,a,p)    t >= a and the first half of every p-second window
//
// Parsing is performed at graph-build time; runtime evaluation is a few
// comparisons and never allocates.

#ifndef STREAMSIGHT_EFFECT_DAG_TIME_EXPR_H
#define STREAMSIGHT_EFFECT_DAG_TIME_EXPR_H

#include <cstdint>
#include <string>

namespace streamsight::effect {

class TimeExpr {
 public:
  enum class Kind { Always, None, Between, After, Before, Period };

  Kind kind = Kind::Always;
  double a = 0.0;
  double b = 0.0;
  double period = 1.0;

  // |rel_us| is microseconds relative to the first frame in the stream.
  bool Evaluate(int64_t rel_us) const;

  // Returns false and fills |error| when the expression is malformed.
  static bool Parse(const std::string& text, TimeExpr* out,
                    std::string* error = nullptr);

  bool IsAlways() const { return kind == Kind::Always; }
};

}  // namespace streamsight::effect

#endif  // STREAMSIGHT_EFFECT_DAG_TIME_EXPR_H
