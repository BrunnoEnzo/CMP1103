# AED - EduStream

Sistema de streaming de aulas ao vivo (áudio e vídeo) em C, GTK 3 e GStreamer para Linux e Windows.

## Arquivos

- `edustream_servidor.c` — Servidor de sinalização (TCP 5050) e retransmissão do vídeo/áudio para os alunos (UDP 5000).
- `edustream_professor.c` — Transmissor do professor (webcam e microfone).
- `edustream_aluno.c` — Cliente e reprodutor do aluno.
- `edustream_common.h` — Funções de rede, GStreamer e estilo compartilhados.

## Compilação

### Linux
```bash
gcc edustream_servidor.c -o edustream_servidor $(pkg-config --cflags --libs gtk+-3.0 gstreamer-1.0 gstreamer-video-1.0) -lpthread -Wall -O2
gcc edustream_professor.c -o edustream_professor $(pkg-config --cflags --libs gtk+-3.0 gstreamer-1.0 gstreamer-video-1.0) -lpthread -Wall -O2
gcc edustream_aluno.c -o edustream_aluno $(pkg-config --cflags --libs gtk+-3.0 gstreamer-1.0 gstreamer-video-1.0) -lpthread -Wall -O2
```

### Windows (MSYS2 UCRT64)
```bash
gcc edustream_servidor.c -o edustream_servidor.exe $(pkg-config --cflags --libs gtk+-3.0 gstreamer-1.0 gstreamer-video-1.0) -lws2_32 -liphlpapi -Wall -O2
gcc edustream_professor.c -o edustream_professor.exe $(pkg-config --cflags --libs gtk+-3.0 gstreamer-1.0 gstreamer-video-1.0) -lws2_32 -liphlpapi -Wall -O2
gcc edustream_aluno.c -o edustream_aluno.exe $(pkg-config --cflags --libs gtk+-3.0 gstreamer-1.0 gstreamer-video-1.0) -lws2_32 -liphlpapi -Wall -O2
```

## Execução

1. **No computador do Professor**:
   - Abra `edustream_servidor` (ou `edustream_servidor.exe`) e clique em **Iniciar Serviço**. Anote o IP exibido no topo.
   - Abra `edustream_professor` (ou `edustream_professor.exe`), deixe o IP como `127.0.0.1` e clique em **Iniciar Aula**.

2. **No computador do Aluno**:
   - Abra `edustream_aluno` (ou `edustream_aluno.exe`).
   - Informe o IP do computador do Professor (ou `127.0.0.1` para teste local).
   - Clique em **Buscar Aula** e depois em **Acessar Aula**.
