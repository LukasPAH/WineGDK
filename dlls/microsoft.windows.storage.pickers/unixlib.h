/*
 * Microsoft.Windows.Storage.Pickers Unix interface
 *
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#ifndef __WINE_MICROSOFT_WINDOWS_STORAGE_PICKERS_UNIXLIB_H
#define __WINE_MICROSOFT_WINDOWS_STORAGE_PICKERS_UNIXLIB_H

#include "wine/unixlib.h"

enum unix_picker_mode
{
    UNIX_PICKER_OPEN = 0,
    UNIX_PICKER_OPEN_MULTIPLE = 1,
    UNIX_PICKER_SAVE = 2,
    UNIX_PICKER_FOLDER = 3,
};

struct picker_show_params
{
    UINT32 mode;
    UINT32 start_location;
    UINT64 x11_window;
    const char *title;
    const char *accept_label;
    const char *filters;
    const char *current_name;
    const char *current_folder;
    char *result;
    UINT32 result_size;
    UINT32 result_len;
    const LONG *cancelled;
};

enum unix_funcs
{
    unix_picker_show,
    unix_funcs_count,
};

#endif
