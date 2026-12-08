WavingCat is a tangible notification system desk companion inspired by the beckoning maneki-neko.
I wanted a trinket you could notice out of the corner of your eye: when the screen shows a random cat photo, it waves!

What you need:
- Original LilyGO T-Display ESP32
- SG90 microservo (with wires)
- A 3D printer
- Arduino IDE

Build and wire the cat:
1. Download the code in this repository
2. 3D print both stl files in this repository (the fixed stand and the servo arm)
3. Fit the ESP32 and servo into the stand. Then add the servo arm on the servo.
4. Wire the servo and plug the ESP32 into your PC using a USB-C cable:
- Orange servo wire (signal)	ESP32 pin 25
- Red servo wire (power)	External supply +5 V
- Brown servo wire (ground)	External supply ground

Run it!
1. In Arduino IDE, install esp32 by Espressif Systems (3.x) through Boards Manager. In Library Manager, install TFT_eSPI, TJpg_Decoder, and ESP32Servo.
2. Copy User_Setup_Select.h from this repo into the installed TFT_eSPI folder, replacing the existing file. This selects the correct screen driver and pins for the ESP32.
3. Open [WavingCat.ino](WavingCat/WavingCat.ino) in Arduino. Make sure the Wifi name and password fields match your Wifi.
4. Connect the ESP32 over USB, select ESP32 Dev Module and the board’s USB port, then click Upload.
5. Run it and have fun!

![WavingCat demo](./wavingcat.gif)
