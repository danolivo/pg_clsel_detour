MODULES = pg_clsel_detour
PGFILEDESC = "pg_clsel_detour - runtime detour of clauselist_selectivity_ext()"

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
