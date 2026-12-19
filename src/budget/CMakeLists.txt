# OLY · budget: F4 tenant budget accounting and governance domain.
# Pure domain: validation, canonical request digests, deterministic identities, period
# state transitions and integer tree/total algebra. No libpq dependency.
oly_define_module(budget DEPS Oly::core Oly::cell Oly::world)
target_sources(oly_budget PRIVATE
    src/budget.cpp
)
