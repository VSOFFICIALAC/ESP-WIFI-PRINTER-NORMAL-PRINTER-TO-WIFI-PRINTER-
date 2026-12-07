# ESP32-S3 Wi-Fi Printer

Give a USB printer Wi-Fi connectivity with an ESP32-S3 print server. It receives print jobs over Wi-Fi and forwards them via USB. A compact 3D-printed case includes an OLED status display and a snap-fit board mount.

The walkthrough uses Windows 11 and a Standard TCP/IP printer port. The screenshots show one example printer and network. Use the driver for your own printer model and the IP address assigned to your ESP32.

## Wiring diagram

![ESP32-S3 Wi-Fi printer wiring diagram with photos of the OLED, ESP32-S3 pinout, and USB-A socket](docs/images/esp32-s3-wifi-printer-wiring.png)

## Before adding the printer

1. Upload the [Arduino sketch](ESP32-S3-PrintServer/ESP32-S3-PrintServer.ino) to your ESP32-S3. Connect the printer to the ESP32-S3's native USB host/OTG port, then power on both devices.
2. On first setup, join the ESP32's `ESP32-PrintServer` Wi-Fi and open `http://192.168.4.1`. Choose your local Wi-Fi network and save the settings. The ESP32 restarts and joins that network.
3. Reconnect the PC to the same local network. Read the ESP32's assigned IP address on the OLED or in your router's device list. Open that address in a browser and check that the dashboard shows the USB printer connected.

## Add the printer in Windows 11

### 1. Open Printers & scanners

Search for **Printers & scanners** from Start and open the result.

![Windows Start search showing Printers & scanners](docs/images/windows-setup/01-printers-and-scanners.png)

### 2. Open the manual setup wizard

Click **Add device** and wait for the scan. When **The printer that I want isn’t listed** appears, click **Add a new device manually**. [Microsoft’s Windows printer setup guide](https://support.microsoft.com/en-us/windows/hardware/printer/add-or-install-a-printer-in-windows)

![Printers & scanners showing Add a new device manually](docs/images/windows-setup/02-add-device-manually.png)

### 3. Choose IP address setup

Select **Add a printer using an IP address or hostname** and click **Next**.

![Add Printer wizard with the IP address or hostname option selected](docs/images/windows-setup/03-add-by-ip-address.jpeg)

### 4. Enter the ESP32’s network address

Choose **TCP/IP Device** and enter the ESP32’s current address in **Hostname or IP address**. Keep the generated **Port name** or give it a descriptive name. The screenshot uses `192.168.1.204` as an example. Clear **Query the printer and automatically select the driver to use** if you want to select the driver yourself, then click **Next**.

![TCP/IP Device selected with an example local network address and port name](docs/images/windows-setup/04-tcp-ip-device.jpeg)

### 5. Set the port to RAW TCP 9100

If Windows shows **Additional port information required**, choose **Custom → Settings**. Set **Protocol** to **Raw**, set **Port Number** to **9100**, and clear **SNMP Status Enabled**. Click **OK**, then **Next**. The screenshot identifies the dialog. The **Custom** option is below the **Standard** option shown selected. [Microsoft’s standard TCP/IP port reference](https://learn.microsoft.com/en-us/troubleshoot/windows-server/printing/standard-port-monitor-for-tcpip)

![Additional port information dialog with Standard and Custom device types](docs/images/windows-setup/05-additional-port-information.jpeg)

### 6. Install the driver and print a test page

Select the manufacturer and the driver for your physical printer. Use **Windows Update** to refresh the list or **Have Disk** to load the manufacturer’s driver INF file. Finish the wizard, then open the new printer’s **Printer properties → General → Print Test Page**. [Microsoft’s printer driver guide](https://support.microsoft.com/en-us/windows/hardware/printer/download-and-install-the-latest-printer-drivers)

![Install the printer driver screen with manufacturer and model lists](docs/images/windows-setup/06-install-printer-driver.jpeg)

## If the test page does not print

- If the dashboard will not open, confirm the ESP32’s current IP address and check that the PC can reach it on the local network.
- If the dashboard opens but shows no printer, check power and the USB cable at the ESP32’s host port.
- If Windows shows **Offline**, check **Printer properties → Ports → Configure Port** for the correct IP address, **Raw** protocol, port **9100**, and **SNMP Status Enabled** cleared.
- If jobs reach the server but never print, verify the printer driver. The RAW bridge forwards the data produced by the Windows driver, so compatibility depends on the printer and its driver.

## Credits

- This project's firmware is adapted from the original [ESP32-S3 PrintServer by WARMW00D](https://github.com/WARMW00D/ESP32-S3-PrintServer). The original copyright notice and MIT terms are in the [firmware license](ESP32-S3-PrintServer/LICENSE).
- USB host support uses [EspUsbHost by tanakamasayuki](https://github.com/tanakamasayuki/EspUsbHost).
