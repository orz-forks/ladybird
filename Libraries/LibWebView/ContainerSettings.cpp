/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/AllOf.h>
#include <AK/CharacterTypes.h>
#include <LibWebView/ContainerSettings.h>

namespace WebView {

static constexpr size_t maximum_container_id_length = 32;

bool is_valid_container_id(StringView id)
{
    if (id.is_empty() || id.length() > maximum_container_id_length)
        return false;
    return all_of(id, [](char character) {
        return is_ascii_lower_alpha(character) || is_ascii_digit(character) || character == '-';
    });
}

}
