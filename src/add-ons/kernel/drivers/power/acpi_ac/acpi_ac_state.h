/*
 * Copyright 2026 RenkuOS Contributors
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _ACPI_AC_STATE_H
#define _ACPI_AC_STATE_H


#include <stdint.h>


struct acpi_ac_state {
	uint8_t		last_status;
	uint64_t	generation;
};


struct acpi_ac_reader_state {
	uint64_t	last_generation;
};


static inline uint8_t
acpi_ac_normalize_status(uint64_t raw_value)
{
	return raw_value != 0 ? 1 : 0;
}


static inline void
acpi_ac_state_init(acpi_ac_state* state, uint64_t initial_raw_status)
{
	state->last_status = acpi_ac_normalize_status(initial_raw_status);
	state->generation = 0;
}


static inline void
acpi_ac_state_set_initial_if_unmodified(acpi_ac_state* state,
	uint64_t initial_raw_status)
{
	if (state->generation == 0)
		state->last_status = acpi_ac_normalize_status(initial_raw_status);
}


static inline void
acpi_ac_state_update(acpi_ac_state* state, uint64_t raw_status)
{
	state->last_status = acpi_ac_normalize_status(raw_status);
	state->generation++;
}


static inline uint8_t
acpi_ac_state_snapshot(const acpi_ac_state* state, uint64_t* generation)
{
	*generation = state->generation;
	return state->last_status;
}


static inline void
acpi_ac_reader_init(acpi_ac_reader_state* reader, const acpi_ac_state* state)
{
	reader->last_generation = state->generation;
}


static inline bool
acpi_ac_reader_has_update(const acpi_ac_reader_state* reader,
	const acpi_ac_state* state)
{
	return reader->last_generation != state->generation;
}


static inline void
acpi_ac_reader_acknowledge(acpi_ac_reader_state* reader, uint64_t generation)
{
	if (generation > reader->last_generation)
		reader->last_generation = generation;
}


#endif	// _ACPI_AC_STATE_H
