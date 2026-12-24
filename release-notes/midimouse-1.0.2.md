# MIDIMouse 1.0.2

## Fixed
- **MPC OS 3.11:** right-click skipped the eraser. 3.11 added a Mute button to the Grid tools, which moved the other icons.
  Right-click now cycles pencil, eraser, mute, select, zoom on 3.11 and later. Older MPC OS versions keep the
  four-icon cycle. MIDIMouse picks the layout from the MPC version by itself.

## Changed
- New `tool_layout` setting: `auto` (default), `4` or `5`. Icon positions you set yourself with `tool1`..`tool8` still win.
- Your settings file is kept on update, and the old default icon positions in it no longer hold the cycle back.

After an MPC OS update, run the installer again: the update removes the part that loads addins at startup.
