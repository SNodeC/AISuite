#include <ai/model/Provider.h>
#include <ai/openai/codex/frontend/CodexBridge.h>
#include <ai/openai/codex/frontend/MqttSource.h>
#include <ai/openai/codex/protocol/JsonLineFramer.h>
#include <nlohmann/json.hpp>

int main() {
    ai::openai::codex::protocol::JsonLineFramer framer(1024);
    bool received = false;
    bool failed = false;
    const auto encoded = ai::openai::codex::protocol::JsonLineFramer::encode({{"installed", true}}, 1024);
    framer.consume(
        encoded,
        [&received](const nlohmann::json& message) {
            received = message.at("installed").get<bool>();
        },
        [&failed](const std::string&) {
            failed = true;
        });
    ai::openai::codex::frontend::CodexBridge sdk({});
    const ai::agent::ObservationBinding binding{.conversation = "example"};
    const ai::openai::codex::frontend::MqttSource mqtt{"mqtt", "sample"};
    const auto source = mqtt.reception();
    const nlohmann::json publication{{"topic", "sample"},
                                     {"id", 1},
                                     {"receivedMs", 42},
                                     {"qos", 0},
                                     {"retained", false},
                                     {"dup", false},
                                     {"bytes", 2},
                                     {"encoding", "base64"},
                                     {"payload", "AP8="}};
    const ai::model::Content content = ai::model::Document{source.server, publication.dump()};
    const auto& document = std::get<ai::model::Document>(content);
    std::string id;
    std::int64_t receivedMs = 0;
    return binding.valid() && source.operation == "mqtt_wait" && received && !failed && sdk.observations().status().state == "disabled" &&
                   source.decode(publication, id, receivedMs).empty() && id == "1" && receivedMs == 42 && document.source == "mqtt" &&
                   document.text == publication.dump()
               ? 0
               : 1;
}
