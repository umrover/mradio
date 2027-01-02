# Rotating Basestation PCB

## Goals for this pcb

- RTK localization with two Quectel LC29H chips
  - LC29H-EA
  - LC29H-BS
- Stepper motors to control pitch and yaw
  - 2x BTT TMC2209 Stepper motor driver (3d printer socket)

i'm assuming this PCB takes 12v from the comms battery, which also powers the radio. steppers can be driven fine off of 12v with the tmc2209
