# Repository-owned package builds

Schema 2 declares the SNode.C requirement as `>=7.0.0,<8.0.0`, matching the CMake requirement for SNode.C 7.0.0 or a later 7.x release. Target lists and family prerequisites are unchanged. Rocky 9's compiler selection and activation belong to this repository's declaration and hook.

The chain supplies tagged source/submodules in `SOURCE_DIR`, independent CI assets in `CI_DIR`, and frozen dependency selections in `DEPENDENCIES_JSON`. The native hook selects its CPack project configuration through `CI_DIR`; local CPack uses that same configuration. Native metadata records exact resolved versions/revisions. Core-ci validates compatibility ranges while planning. The selected SNode.C 7.x version and revision are frozen for each build.
