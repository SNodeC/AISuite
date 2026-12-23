#include <ai/model/Provider.h>
#include <ai/openai/codex/frontend/AutonomousController.h>
#include <ai/openai/codex/frontend/CodexBridge.h>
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
    ai::openai::codex::frontend::AutonomousController controller;
    controller.bridge().setSender([](const nlohmann::json&) {
        return ai::openai::codex::frontend::SendResult::Unavailable;
    });
    auto& observations = controller.bridge().observations();
    const ai::agent::ObservationBinding binding{.conversation = "example"};
    const ai::agent::Observation offer{7, 1, 42, ai::agent::ObservationClock::now(), "{}"};
    const ai::model::Content content = ai::model::Document{"example.sensor", offer.content};
    const auto& document = std::get<ai::model::Document>(content);
    const bool registered = observations.addSource(7, {"example", "sensor"});

    return binding.valid() && binding.capacity == 1 && registered && received && !failed && observations.status().state == "disabled" &&
                   document.source == "example.sensor" && document.text == offer.content && !controller.ready()
               ? 0
               : 1;
}
