# Make a Druta skin

A skin changes the colors of Druta. You can use the same file in **Focused**
and **Verbose (Classic)**. Switching skins leaves your GPU settings alone.

## Try a skin

1. Open the **Layout** dropdown in Druta. In a small window, look under **View**.
2. Choose **Load custom skin...** and open [example.druta-theme](example.druta-theme)
   from the folder that contains `druta-ui.exe`.
3. Try both layouts. To go back to the original colors, choose **Default colors**.

## Make your own

Copy the example file and open the copy in Notepad. You can also start with
just these three lines.

```ini
name = Ocean
button = #24466D
accent = #85D9FF
```

Save the file as **Ocean.druta-theme**. In Notepad, choose **All files** and
**UTF-8** so the name does not end in `.txt`. Load the file in Druta. Each time
you edit it, save it and load it again to see your changes.

- Give your skin a short name. Use up to 64 bytes of UTF-8 text. Avoid tabs and `##`.
- Set at least one color. Leave out any color you want the layout to choose.
- Use the lowercase keys below. Write each key once, on its own line.
- Write each color as `#` and six digits from `0–9` or `A–F`. The first pair
  sets red, the middle pair green and the last pair blue.
- To leave a note, start a new line with `//`. Keep the file at or below 16 KB.

## Choose your colors

| Key | What changes |
| --- | --- |
| `background` | Main window background |
| `panel` | Inner panels and popup backgrounds |
| `text` | Main text |
| `muted` | Dimmed text |
| `border` | Borders and dividing lines |
| `title`, `title_active` | Title bars of inactive and active windows |
| `menu` | Menu bar |
| `field` | Input boxes and scrollbar tracks |
| `button` | Buttons and scrollbar handles |
| `header` | Section and table headings, selected menu items |
| `tab`, `tab_selected` | Other tabs and the selected tab |
| `hover` | Controls under the pointer |
| `pressed` | Controls while you press them |
| `accent` | Check marks, slider handles, keyboard focus and selected tab lines |

Try light text on dark backgrounds. Check that you can read labels while
you hover over buttons and press them. Warnings and some special controls
keep their own colors. Risk indicators can override the background and borders.

## If the skin does not load

Check the line Druta points to. For example, change `button = blue` to
`button = #24466D`. A failed load keeps your current colors.

Druta remembers the file location in live mode. If you move the file, load it
again from the new location. If Druta cannot read it at startup, it uses the
layout's original colors.
