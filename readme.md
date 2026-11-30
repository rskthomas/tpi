# Transferencia de archivos: TCP vs. híbrido (TCP + UDP)

Dos implementaciones en C diseñadas para transferir archivos y comparar
el rendimiento entre un enfoque **TCP puro** y una arquitectura
**híbrida (TCP para control de flujo + UDP para transferencia de
datos)**. Ambas incluyen verificación de integridad mediante **SHA-256**
y medición de tiempos con `CLOCK_MONOTONIC`.

## Arquitectura

-   **TCP puro:** transfiere tanto los metadatos (`file_info`) como el
    contenido del archivo a través de un único socket `SOCK_STREAM`.
-   **Híbrido (TCP + UDP):**
    -   **Canal de control (TCP con `TCP_NODELAY`):** gestiona el envío
        de metadatos (nombre, tamaño y hash SHA-256), la sincronización
        inicial (`OK`) y los reportes selectivos de paquetes faltantes
        (ACK/NACK).
    -   **Canal de datos (UDP):** transfiere datos en ráfagas mediante
        una **ventana deslizante con repetición selectiva**
        (`WINDOW_SIZE = 64`). Utiliza paquetes ajustados al MTU
        (`PAYLOAD_SIZE = 1400 bytes`) para evitar la fragmentación IP,
        buffers de socket ampliados (`2 MB`) y detección de pérdidas por
        timeout (`SO_RCVTIMEO = 50 ms`), con retransmisión selectiva.

## Compilación

Los siguientes comandos permiten compilar tanto la versión TCP como la
versión híbrida. Se requiere OpenSSL (`libcrypto`).

``` bash
gcc -O2 server.c -o server -lcrypto
gcc -O2 client.c -o client -lcrypto
```

## Uso

1.  **Iniciar el servidor:**

    ``` bash
    ./server <puerto>
    ```

2.  **Ejecutar el cliente:**

    ``` bash
    ./client <hostname_o_ip> <puerto> <archivo>
    ```

3.  **Ejecutar pruebas automatizadas (opcional):**

    Ajustá `IP_ADDRESS`, `PORT` y las rutas de los archivos en
    `iterar.sh`. Luego:

    ``` bash
    chmod +x iterar.sh
    ./iterar.sh
    ```

