Import("env")

# Auf Rechnern mit Device-Guard/AppLocker wird die pip-Launcher-Datei esptool.exe blockiert.
# Python selbst ist erlaubt, daher esptool als Modul aufrufen.
esptool_cmd = '"$PYTHONEXE" -m esptool'
env.Replace(OBJCOPY=esptool_cmd, ERASETOOL=esptool_cmd, UPLOADER=esptool_cmd)
