# Light Sensing Bookmark

Made by Kyjuany Cintron

A bookmark that knows when you're reading. A light sensor in the tip of a 3D-printed leaf bookmark tells an ESP32 inside an apple-shaped case when the book is open, so it can time your reading sessions and keep track of your streak.

[Full documentation](https://kyjuanyacf.github.io/creative_embedded_systems/module_4)

![Bookmark demo](images/bookmark_demo.gif)

## How it works

- When the bookmark is inside a closed book, the sensor is in the dark and the bookworm goes to sleep
- Pull the bookmark out and light hits the sensor, so the reading timer starts
- Slide it back in and you get a summary of your session, today's total and your streak
- Hold the left button when you finish a book to count it and reset the book timer
- Your stats are saved, so they're still there after unplugging

When the book is closed, the ESP32 deep-sleeps and only wakes every 2 seconds to check the sensor, so it saves battery.

## Hardware

- ESP32
- Photoresistor
- 10kΩ resistor
- Small LiPo battery
- 3D-printed apple case and leaf bookmark (files in `enclosure/`)

![Fritzing diagram](images/fritzing.png)

3V → photoresistor → GPIO 32 → 10kΩ resistor → GND
