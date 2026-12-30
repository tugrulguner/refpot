SQL preview can use a primary-key lookup for a single-table `SELECT` with additional `AND` conditions. `explain=True` reports `KEY_LOOKUP` and `FILTER`; every condition still applies.
