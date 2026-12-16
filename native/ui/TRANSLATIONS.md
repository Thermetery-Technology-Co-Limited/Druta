# Translate Druta

## Change the language

Use the language list in the top bar. On small windows, open **View**.
Pick **English**, **Português** (Brazil), **简体中文** (Simplified Chinese)
or **繁體中文** (Traditional Chinese). The next screen uses your choice.
Druta saves the language on this PC in live mode.

If a Chinese option is grey, install the Chinese language fonts in Windows
and restart Druta. The app looks for Microsoft YaHei, Microsoft JhengHei,
SimSun, MingLiU or SimHei. It uses fonts already on your PC.

## Fix a translation

1. In the Druta source code, open the folder `native/ui/translations`.
   Look for the English text in the files ending in `.tsv`.
2. Copy the file and open it in a text editor or a spreadsheet. Use UTF-8.
   Split columns at tabs. Keep every column as text.
3. Change only the words in your language. Keep one row per phrase.
4. Save the file with the same name, using UTF-8 and tabs.
5. Send a pull request on GitHub. Include the page name and a screenshot if
   the old text was hard to read. You can also open an issue with the English
   text and the translation you suggest.

The four columns always follow this order.

| English | Portuguese (Brazil) | Simplified Chinese | Traditional Chinese |
| --- | --- | --- | --- |
| Apply | Aplicar | 应用 | 套用 |
| Cancel | Cancelar | 取消 | 取消 |

## What to keep

- Leave the English column in place. Druta uses it to find each phrase.
  There is no title row in the file.
- Keep technical names like `XBAR`, `SYS`, `GPU`, `V/F`, `NVVDD`, `P0`
  and units like MHz and mV. Keep shortcuts and file names.
- Keep codes such as `%s`, `%u`, `%.2f` and `%%` in the same order.
  Druta puts names and numbers there.
- Use `\n` for a new line, `\t` for a tab, `\s` for a space at the end and `\\`
  for a backslash. Do not press Enter inside a phrase.
- Keep buttons short. Check that a warning still says what can go wrong
  and when a change will take effect.

## Test a change

Translations are built into Druta. Editing a file beside the app will not
change the words. Build the native UI and run `druta-ui.exe --preview`
to check both layouts with sample data. The build checks the columns,
repeated English phrases and number codes. If Druta cannot find a phrase,
it shows the English text.

Developers adding a phrase should use `tr("English text")` in the view.
Use `tr_label("Apply##panel")` for a button with a hidden ID. Put just
**Apply** in the table. Reuse an existing row if it already fits.
Keep hardware names, user profile text, driver output and diagnostic logs
in their original form. A new language also needs a new option, a matching
column in every table and a font that can display its characters.
