#!/bin/bash

IP_ADDRESS="localhost"
PORT="1233"

for i in {0..4}; do
  INPUT_FILE="../text_files/text_$i.txt"
  OUTPUT_FILE="output_$i.txt"

  
  # Corre cada cliente 5 veces y guarda el output en un archivo
  for j in {0..4}; do
  ./client "$IP_ADDRESS" "$PORT" "$INPUT_FILE" >> "$OUTPUT_FILE"
  sleep 1
  done

  echo "Envío de archivos $INPUT_FILE finalizado"
done
