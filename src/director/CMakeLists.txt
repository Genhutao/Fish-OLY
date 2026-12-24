# OLY · director: persistent director control plane over F5 timeline sessions.
# Pure domain: vocabulary, state algebra, validation, canonical digests and
# deterministic injection/recall identities. No libpq dependency.
oly_define_module(director DEPS Oly::core Oly::cell Oly::world Oly::timeline)
target_sources(oly_director PRIVATE
    src/director.cpp
    src/autonomy.cpp
)
