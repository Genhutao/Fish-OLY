# OLY · timeline: F5 persistent session lineage, branches, cutpoints and retention pins.
# Pure domain: validation, canonical digests, deterministic identities, chain construction
# and conversion into the pure lineage::Lineage graph. No libpq dependency.
oly_define_module(timeline DEPS Oly::core Oly::cell Oly::world Oly::lineage)
target_sources(oly_timeline PRIVATE
    src/timeline.cpp
)
