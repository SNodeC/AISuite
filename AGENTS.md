# AISuite documentation instructions

## Packaging and workspace layout

Canonical source: `/home/voc/projects/snodec/AISuite`. Persistent agent builds use `/home/voc/projects/snodec/build/codex/AISuite/<configuration>`; manual builds use `/home/voc/projects/snodec/build/qtcreator/AISuite/<configuration>`. Temporary builds use `/tmp/codex/build/AISuite/<task>`. Additional checkouts require owner approval. Never install verification packages on the host.

The corrective qualification uses `/home/voc/projects/snodec/build/codex/AISuite/correct-{native,asan,nows}` with private `sdk` prefixes and a native `consumer`. The no-WebSocket baseline is `before-nows`. The read-only UI build uses `/home/voc/projects/snodec/build/codex/CodexUI/correct-native`.

The push SDK build uses `/home/voc/projects/snodec/build/codex/AISuite/agent-v4` with the private `sdk` installation and `consumer` build.

The GCC Release build for the local stdio deployment uses `/home/voc/projects/snodec/build/codex/AISuite/local-stdio-release/` with the matching SNode.C stage at `/home/voc/projects/snodec/build/codex/snode.c/local-stdio-release/root/usr/local/`.

The observation integration uses `/home/voc/projects/snodec/build/codex/AISuite/observations` (GCC Release and private `stage`), `observations-consumer` and `observations-gcc-asan` under the same parent. `observations-asan` is the distinct Clang configuration. For the post-review SDK qualification, use the separate `obs-cr` (GCC Release and private `stage`), `obs-cr-consumer` and `obs-cr-asan` profiles under the same parent to preserve the published revision’s build products. For runtime-operation qualification use `obs-runtime` with its private `stage`, `obs-runtime-asan` and `obs-runtime-consumer` under the same parent. The unchanged UI builds against that stage in `/home/voc/projects/snodec/build/codex/CodexUI/obs-runtime`. The matching framework stage is `/home/voc/projects/snodec/build/codex/snode.c/mqttmcp-79fcd5d-gcc/stage`.

The terminal-evidence qualification uses `/home/voc/projects/snodec/build/codex/AISuite/obs-terminal` with its private `stage`, `obs-terminal-asan` and `obs-terminal-consumer` under the same parent and `/home/voc/projects/snodec/build/codex/CodexUI/obs-terminal`. Run CTest with umask `0002` inside a private test directory. Preserve the earlier `obs-runtime` stages and evidence.

`VERSION` supplies the CMake project version. The three existing compiled libraries are shared runtime files in `aisuite`; headers, linker names, CMake exports and the frontend SDK belong to `aisuite-dev`. Keep `AISuite::` exported target names. `tests/consumer` compiles and runs against a staged installation. Real app-server, end-to-end and live-provider tests require their documented environments.

Formatting and analysis configurations match the shared canonical baseline. Explicit formatting modules discover owned `src/` and `tests/` C++, root/subdirectory and repository-owned `ci/` CMake files and the frontend SDK build definition; generated protocol, third-party, build and checkout files are excluded. Ordinary builds never format sources.

## Markdown formatting

- Write each prose paragraph on one physical source line. Do not manually wrap prose to a fixed column width; let the renderer wrap to the available width.
- Keep links and inline code within the same source line as the surrounding sentence. Keep each list item's prose paragraph on one source line too.
- Use blank lines between paragraphs and other blocks. Preserve intentional newlines in code blocks, tables and genuinely line-oriented content; do not insert hard breaks into ordinary prose.
- Check README changes for unintended rendered line breaks, particularly around links. A formatter must not reintroduce hard-wrapped prose.
