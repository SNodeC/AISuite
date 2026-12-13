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
    return binding.valid() && mqtt.reception().operation == "mqtt_wait" && received && !failed &&
                   sdk.observations().status().state == "disabled"
               ? 0
               : 1;
}
