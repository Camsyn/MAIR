#include <json/json.h>

#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>

namespace {

bool parse(const std::string &Text, Json::Value *Root) {
  Json::CharReaderBuilder Builder;
  const std::unique_ptr<Json::CharReader> Reader(Builder.newCharReader());
  std::string Errors;
  return Reader->parse(Text.data(), Text.data() + Text.size(), Root, &Errors);
}

} // namespace

int main(int argc, char **argv) {
  int Failures = 0;
  Json::Value Root;
  const std::string Document = "{\"a\":1,\"b\":[true,null,\"x\"],\"c\":{}}";
  if (!parse(Document, &Root))
    ++Failures;
  if (!Root.isObject() || !Root.isMember("a") || !Root["a"].isInt() ||
      Root["a"].asInt() != 1)
    ++Failures;
  if (!Root["b"].isArray() || Root["b"].size() != 3 || !Root["b"][0].isBool() ||
      !Root["b"][0].asBool())
    ++Failures;
  if (!Root["b"][1].isNull() || !Root["b"][2].isString() ||
      Root["b"][2].asString() != "x")
    ++Failures;
  if (!Root["c"].isObject())
    ++Failures;
  Json::Value Invalid;
  if (parse("{", &Invalid))
    ++Failures;
  for (int index = 1; index < argc; ++index) {
    std::ifstream input(argv[index], std::ios::binary);
    if (!input) {
      std::cerr << "cannot open " << argv[index] << '\n';
      return 1;
    }
    const std::string text(std::istreambuf_iterator<char>{input}, {});
    for (int round = 0; round < 64; ++round) {
      Json::Value parsed;
      if (!parse(text, &parsed)) {
        std::cerr << "cannot parse " << argv[index] << '\n';
        return 1;
      }
    }
  }
  std::cout << "failures=" << Failures << "\n";
  return Failures == 0 ? 0 : 1;
}
