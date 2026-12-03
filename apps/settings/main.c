/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "../../gui/app/ntos_app.h"

extern const struct app_def app_settings;

int main(int argc, char **argv)
{
    return ntos_app_main(&app_settings, argc, argv);
}
