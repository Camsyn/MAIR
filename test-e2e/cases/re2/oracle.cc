#include "re2/re2.h"

#include <iostream>
#include <string>

int main() {
  int failures = 0;
  if (!RE2::FullMatch("abc", "a.c"))
    ++failures;
  if (!RE2::PartialMatch("cat dog", "(cat|dog)+"))
    ++failures;
  std::string word;
  if (!RE2::PartialMatch("one # two", "(\\w+)", &word) || word != "one")
    ++failures;
  RE2::Options options;
  options.set_log_errors(false);
  RE2 invalid("[", options);
  if (invalid.ok())
    ++failures;
  const RE2 entry("(?:cat|dog):([0-9]+)");
  std::string records;
  for (int line = 0; line < 1024; ++line)
    records += "cat:11 skip:97 dog:31\n";
  for (int round = 0; round < 32; ++round) {
    absl::string_view remaining(records);
    int value, count = 0, sum = 0;
    while (RE2::FindAndConsume(&remaining, entry, &value)) {
      ++count;
      sum += value;
    }
    if (count != 2 * 1024 || sum != 42 * 1024)
      ++failures;
  }
  std::cout << "word=" << word << " failures=" << failures << "\n";
  return failures == 0 ? 0 : 1;
}
