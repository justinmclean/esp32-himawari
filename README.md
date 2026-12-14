# Himawari viewer

The latest picture of Australia from the Himawari-9 weather satellite, on an M5Stack CoreS3, looped over the last hour so you can watch the cloud move.

![The loop in infrared, and zoomed in on the Queensland coast](docs/screens.png)

## What it does

- **The loop** plays the last hour of pictures, 10 minutes apart: half a second each, and two seconds on the newest. The dots under the picture show where it is in the loop, and the line above them says when the picture was taken (local time) and how long ago.
- **Auto, Colour or Infrared.** True colour looks like a photo but is dark at night. Infrared shows cloud by its temperature, day and night, with the coldest (highest) cloud brightest. Auto uses true colour in the daytime over central Australia and infrared at night, choosing once for the whole loop.
- **Loop or Latest.** Latest holds the newest picture still.
- **Zoom.** Tap the picture to see that spot at twice the detail. Tap again to go back.
- **Setup** changes the Wi-Fi or the time zone.

A new picture appears about 12 minutes after it's taken. The board checks every 2 minutes while one is due, so the newest on show is usually 12 to 14 minutes old.

## Setup

The first time it starts, the board opens its own Wi-Fi network, `Himawari`. Scan the QR code on the screen or join it from your phone. Your phone shows the setup page as "Sign in to network". Fill in:

- your Wi-Fi;
- your time zone, for local times.

Both stay on the board.

If the board already knows a Wi-Fi network (from another app on the same Launcher), it joins it straight away.

## How it works

The Japan Meteorological Agency puts a picture of its Australia sector (110 to 155 E, 10 to 45 S) on its [Himawari Real-Time Image](https://www.data.jma.go.jp/mscweb/data/himawari/) page every 10 minutes, at a fixed address for each time of day, for example `img/aus/aus_trm_0910.jpg` (true colour, 09:10 UTC) or `aus_b13_0910.jpg` (infrared). Until a new picture is up, its address still holds yesterday's, so the board checks the Last-Modified time to tell them apart.

The pictures are 901 x 701 JPEGs of 110 to 220 KB. The board downloads each one over HTTPS (it checks the site's GlobalSign certificate), decodes it at a quarter of the size (225 x 175) for the loop, and keeps the original for zooming. The hour's 7 pictures take about 1.5 MB of the CoreS3's 8 MB PSRAM.

## The pictures

The pictures are JMA's, under its [website terms of use](https://www.jma.go.jp/jma/en/copyright.html) (Public Data License 1.0, compatible with CC BY 4.0), which ask for the source to be cited. The true colour pictures are JMA's [True Color Reproduction imagery](https://www.jma.go.jp/jma/jma-eng/satellite/introduction/TCR.html), made with software from NOAA/NESDIS and CSU/CIRA, who are credited with JMA. The app shows the credit under the picture. Each board fetches its own copy, and this repository holds only code, apart from the screenshots above.

## Checking it

Over USB serial, `stats` lists the pictures held, `fetch` checks for a new one now, `shot` sends the screen (`python3 tools/screenshot.py /dev/cu.usbmodem1101 out.png`), and `tap X Y` touches it.

## Build

```bash
cd firmware
pio run -t upload
```

It is built to fit a 1.375 MB [Launcher](https://github.com/bmorcelli/Launcher) slot, and the build fails if it doesn't.

## Credits

- Pictures: Source: Japan Meteorological Agency website. True colour: JMA, NOAA/NESDIS and CSU/CIRA.
- Setup page: [WiFiManager](https://github.com/tzapu/WiFiManager).

## Licence

MIT
