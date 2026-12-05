# CheekyRender

Copyright (C) 2026 ClarkCheekyKent

CheekyRender is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, version 3 of the License (see `LICENSE`), with the additional
terms and the additional permission below, which are made under section 7 of
that License.

This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

## Additional terms (GPLv3 section 7)

### 1. Author attribution, section 7(b)

The following is the **Author Attribution** for this work:

> CheekyRender by ClarkCheekyKent
> https://github.com/ClarkCheekyKent/CheekyRender
> Support the original author:
> Stripe: https://donate.stripe.com/fZufZg5am97b0b12IO8ww00
> Ko-fi: https://ko-fi.com/cheekykent

Anyone who conveys this work, or any work based on it, in source or object
form, must:

a. keep this `NOTICE.md` file, including the Author Attribution, unaltered
   except for adding their own notices below it;

b. where the work displays Appropriate Legal Notices in its user interface
   (in CheekyRender, the launcher's Donate screen and any About screen), keep the
   Author Attribution displayed there, including the donation links above, in
   a form that is at least as visible as any donation or support link they add
   for themselves; and

c. state in the documentation of any work based on this one (for example its
   README) that it is based on CheekyRender by ClarkCheekyKent, with a link to
   the repository above.

You may add your own attributions and donation links next to the Author
Attribution. You may not remove or replace it.

### 2. Marking of modified versions, section 7(c)

Modified versions must be marked as changed, with the date of the change, and
must not be presented as the original CheekyRender or as endorsed by its
author.

### 3. Trademarks, section 7(e)

This License does not grant rights to use the name "CheekyRender" or the
author's names or logos to name or promote a modified version, except as
needed to give the attribution required above.

## Additional permission (GPLv3 section 7, linking exception)

If you modify this program, or any covered work, by linking or combining it
with the NVIDIA DLSS SDK or NVIDIA Streamline (or a modified version of those
libraries), containing parts covered by the terms of their respective NVIDIA
licenses, the licensors of this program grant you additional permission to
convey the resulting work. Corresponding Source for a non-source form of such
a combination shall not include the source code for the parts of those NVIDIA
libraries used as well as that of the covered work.

## Third-party components

| Component | License | How it is used |
| --- | --- | --- |
| OpenXR SDK / loader (Khronos) | Apache-2.0 | Fetched at build time; loader shipped with releases |
| NVIDIA DLSS SDK | NVIDIA DLSS SDK license | Optional, fetched at build time; its `LICENSE.txt` is shipped as `licenses/NVIDIA-DLSS.txt` |
| Microsoft DXC / Windows SDK | Microsoft terms | Build tools only, not redistributed |
| PureDark AFW (`PDAFWPlugin.dll`, its interface, and the original AFW shader bytecode in `src/hook/afw_shaders/`) | Used with PureDark's permission, with credit | AFW mode; the DLL is user-supplied and not in this repository |

AFW (Asynchronous Frame Warp) is the work of PureDark and is used in CheekyRender
with his permission. Thank you.
