# OLY · entitlement: persistent subscription/entitlement intent ledger (F4+).
# Pure domain: vocabulary, row shape validation, canonical digests, deterministic
# subscription/translation identities and deterministic budget command identities.
oly_define_module(entitlement DEPS Oly::core Oly::cell Oly::budget Oly::world)
target_sources(oly_entitlement PRIVATE
    src/entitlement.cpp
)
