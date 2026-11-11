# plant-senser: the problem

Final version (2026-11-10). It replaces the two M1 memos (memo-quinn.txt,
memo-larry.txt), which are kept unchanged as the M1 record.

## The users
Two real households, as examples of one kind of user: someone who keeps plants
alive without checking every pot every day.

- **Kiara**, Quinn's friend: a biology major with well over 20 houseplants.
  Keeping every one of them watered properly is a constant worry, and she has
  lost plants to too much and too little attention.
- **Larry's parents**: they grow decorative flowers (roses) and food plants
  (jalapeño peppers), and have lost plants to underwatering, overwatering, and
  conditions around the plant (heat, dry air).

## The problem
Plants die from water given at the wrong time: too little, too much, or on a
schedule that ignores the weather. The owner can't see how fast a pot is
drying, so they either check constantly or guess.

## Why a device, not an app
Watering apps (Planta, for example) run on a calendar: water every N days,
whether the week was hot and dry or cool and humid. Larry's parents also found
that apps need the owner to type in data, and bad input leads to bad advice.
A sensor in the pot measures what is actually happening, all the time, with
nobody entering anything. It can catch a fast drying trend (a heat wave, a
heater turning on) before the plant wilts, even when nobody is home.

## The sensors, and why two
- **Soil moisture** (capacitive probe) says where the pot is now.
- **Air temperature and humidity** (BME280) say how fast it is drying: warm,
  dry air pulls water out of soil and leaves much faster than cool, humid air
  (evapotranspiration).

They feed one forecast, not two separate readings: "at the current drying
rate, this pot reaches its plant's threshold in about 30 hours." The
threshold comes from a small hand-built table of species (a succulent wants to
dry out, a fern doesn't).

## What the device does
- One device watches one pot. Kiara's 20+ plants would need one each.
- It tells the owner when the pot will need water and why: a status LED on
  the device, a dashboard on the home network (port 8080, home network only),
  and a command-line tool (plantctl).
- It works with the network cable unplugged. It makes no network calls except
  serving its own dashboard. No cloud, no AI service, no pretrained model:
  the forecast is our own code.
- It runs unattended: a power cut costs at most about a minute of history and
  never corrupts it, and a hung or crashed process is restarted automatically,
  with a hardware watchdog behind the supervisor.
- A button ("I watered it") marks a watering. An automatic pump (relay) is
  optional and may be dropped; the core of the project is the reminder.

## What we claim, and what we don't
- Moisture is reported as a percent of **this pot's calibrated dry-to-wet
  range**, not as true soil water content, and pots with different soil are
  not compared.
- Species thresholds are coarse bands from care guides, not optimal values for
  plant health.
- No light sensor (Larry's memo named light as a cause; it is out of scope).
- Any replayed or synthesized data is labeled as such everywhere it appears.

## Risks named at M1
- Coordination between the two partners (Quinn's memo).
- Water and soil damaging the sensors or wiring (Larry's memo): the
  electronics must be sealed, and probe faults must show up honestly
  ("probe fault"), never as a plausible reading.

## Where the details are
DESIGN.md (architecture, failure table, evaluation plan) and EVALUATION.md
(results so far).
