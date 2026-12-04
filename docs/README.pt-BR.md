## PS2Recomp: PlayStation 2 Static Recompiler (fork with game ports)

[English](../README.md) | **Português (Brasil)**

**Download:** [Windows](https://github.com/batatinhafcbatatinha-pixel/PS2Recomp/releases/latest/download/PS2Recomp-windows.zip) (código-fonte + `Launcher.exe`: descompacte e abra `Launcher.exe`) · [Linux](https://github.com/batatinhafcbatatinha-pixel/PS2Recomp/releases/latest/download/PS2Recomp-linux.zip) · [macOS](https://github.com/batatinhafcbatatinha-pixel/PS2Recomp/releases/latest/download/PS2Recomp-macos.zip) (só código-fonte, quebras de linha LF, sem launcher: veja [DEVELOPING.md](DEVELOPING.md)).

Fork do [ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp) com um runtime mais rápido e mais completo e um launcher que
traduz, compila e inicia um jogo a partir do **seu próprio disco**, sem arquivos por jogo no repositório.
Nenhum conteúdo dos jogos (imagem de disco, executável, dados ou código gerado) está neste repositório.

## Como jogar

Windows 10/11 x64. Cerca de 20 a 40 GB livres e de uma a várias horas para a primeira compilação de um jogo.

1. Obtenha este repositório, de um destes jeitos:
   - `git clone --recurse-submodules https://github.com/batatinhafcbatatinha-pixel/PS2Recomp.git`, ou
   - **Code > Download ZIP** e descompacte, ou
   - só o [`Launcher.exe`](https://github.com/batatinhafcbatatinha-pixel/port-installer/releases/latest/download/Launcher.exe):
     execute, escolha uma pasta, e ele baixa este repositório lá.
2. Execute **`Launcher.cmd`** (na primeira vez ele baixa o `Launcher.exe` das
   [releases do port-installer](https://github.com/batatinhafcbatatinha-pixel/port-installer/releases)).
3. Clique em **CHOOSE ISO...** e escolha a imagem do seu disco (`.iso`). O jogo é reconhecido pelo disco.
4. Confirme **Install**. O launcher instala o que estiver faltando (Python, Visual Studio C++ Build Tools, CMake, Ninja,
   Ghidra + a extensão de PS2, Java), copia e confere os arquivos do jogo, traduz o código do jogo e o compila.
   Pode interromper com segurança: etapas já concluídas são puladas na próxima vez. Log: aba **Install** e `.local/ports/<id do disco>/setup-log.txt`.
5. **PLAY**. **PC settings** no launcher, ou **F1** (Back+Start no controle) dentro do jogo: modo de vídeo,
   resolução, limite de quadros, V-Sync, placa de vídeo, controles, idioma, volume.

## Mais

Diferenças em relação ao upstream e como compilar: [DEVELOPING.md](DEVELOPING.md).

A documentação do projeto original está no [wiki](https://github.com/ran-j/PS2Recomp/wiki) dele.
