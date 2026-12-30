# iOS 27.2 en el Redmi Note 13 4G (`sapphire`)

*[In English](README.md)*

iOS 27.2 funcionando de forma nativa en un Xiaomi Redmi Note 13 4G (`sapphire`, `sapphiren`): Snapdragon 685 (SM6225), Adreno 610
y 6 GB de memoria. No hay un Android debajo ni una máquina emulada: el kernel XNU abierto de Apple, compilado con los
controladores de este móvil, arranca el sistema de Apple.

Es una adaptación de [HackiOS](https://github.com/oosexgang/hakios-xnu-kernel). El repositorio es su código con lo que hacía falta
para este móvil: controladores del kernel, cambios en el motor gráfico, el puente de telefonía y los tweaks.

> **No hay ninguna imagen para descargar.** Una imagen que funcione lleva archivos de Apple, Qualcomm y Xiaomi que aquí nadie puede
> repartir. Esto es código fuente: se compila con los archivos de tu propio móvil y tu propio IPSW. Es para quien ya compila kernels.

> **Puedes perder tus datos.** Necesita el bootloader desbloqueado y una partición propia. Haz antes copia de todo, incluidas
> `persist` y las particiones del módem. No es un teléfono para el día a día: **no cuentes con él para llamadas de emergencia**,
> que nunca se han probado.

## Qué funciona

Visto en un solo móvil, el 30-12-2026 o en los días anteriores, con iOS 27.2 (24B119).

| Qué | Estado |
| --- | --- |
| Pantalla de inicio, aplicaciones, Ajustes, widgets | Funciona |
| GPU (Adreno 610) | Funciona: Metal con Arcturus Engine, con Liquid Glass |
| Pantalla | 1080x2400 a 120 Hz; el brillo funciona |
| Táctil, botones, vibración | Funciona |
| Wi-Fi | Funciona: 802.11n a 2,4 GHz, unos 4,3 MB/s; si el enlace muere en silencio, lo detecta y se reconecta |
| Bluetooth | La música funciona; las llamadas por los auriculares, no |
| Llamadas | Funcionan en los dos sentidos, con altavoz y silencio |
| SMS | Envía y recibe. MMS sin probar |
| Datos móviles | Funcionan: 4G, unos 22 Mbit/s medidos |
| Modo avión | Funciona |
| Sonido y micrófono | Funcionan |
| Cámaras | Funcionan la principal (12 y 108 MP), la frontal (7 y 16 MP) y la macro. El gran angular no da imagen |
| Vídeo | Graba en 720p con el procesador: no hay controlador para el códec por hardware |
| Huella | El sensor de la pantalla funciona como Touch ID; poco probado |
| Código, carga, batería, linterna, control de temperatura | Funcionan |
| Jailbreak y tweaks | Funcionan (ElleKit, Sileo) |
| Punto de acceso personal | No funciona |
| Face ID, NFC | No funcionan |

### Velocidad

Fotogramas por segundo en movimiento, en una pantalla de 120 Hz, medidos en el móvil:

| Al deslizar una web en Safari | Antes del último arreglo | Ahora |
| --- | --- | --- |
| Cuatro webs, una tras otra | 85 / 84 / 62 / 64 | 102 / 120 / 109 / 107 |

La interfaz va casi siempre entre 90 y 113. Lo más lento es Buscar (unos 72) y el Centro de control (unos 87). Los dos primeros
minutos tras encender va más lento, mientras iOS arranca sus servicios.

## Documentación (en inglés)

- [Compilar](docs/BUILDING.md)
- [El firmware que tienes que poner tú](docs/FIRMWARE.md)
- [Créditos y licencias](CREDITS.md)

## Estado del proyecto

El autor da esta adaptación por terminada. Se pueden avisar fallos, pero no se promete arreglarlos.

Sin relación con Apple, Xiaomi ni Qualcomm. iOS, iPhone, Face ID y Touch ID son marcas de Apple.
