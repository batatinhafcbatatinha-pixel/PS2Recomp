## PS2Recomp: PlayStation 2 Static Recompiler (fork with game ports)

[English](../README.md) | **Português (Brasil)**

**Download:** [Windows](https://github.com/batatinhafcbatatinha-pixel/PS2Recomp/releases/latest/download/PS2Recomp-windows.zip) (código-fonte + `Launcher.exe`: descompacte e abra `Launcher.exe`) · [Linux](https://github.com/batatinhafcbatatinha-pixel/PS2Recomp/releases/latest/download/PS2Recomp-linux.zip) · [macOS](https://github.com/batatinhafcbatatinha-pixel/PS2Recomp/releases/latest/download/PS2Recomp-macos.zip) (só código-fonte, quebras de linha LF, sem launcher: compile com os `build-linux.sh` / `build-macos.sh` dos jogos).

Fork do [ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp) com um runtime mais rápido e mais completo, um conjunto de
perfis de jogos em [`games/`](../games/) e um launcher que compila e inicia esses jogos a partir do **seu próprio disco**.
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
   Pode interromper com segurança: etapas já concluídas são puladas na próxima vez. Log: aba **Install** e `games/<game>/setup-log.txt`.
5. **PLAY**. **PC settings** no launcher, ou **F1** (Back+Start no controle) dentro do jogo: modo de vídeo,
   resolução, limite de quadros, V-Sync, placa de vídeo, controles, idioma, volume.

## Capturas de tela

O ponto mais avançado que cada jogo alcançou até agora nas builds nativas, capturado dos ports em execução.

<table>
<tr>
<td align="center" valign="top" width="50%">
<img src="screenshots/codwaw-ff.jpg" alt="Call of Duty: World at War - Final Fronts" width="100%"><br>
<b>Call of Duty: World at War - Final Fronts</b><br>
<sub>Primeira missão</sub>
</td>
<td align="center" valign="top" width="50%">
<img src="screenshots/gta-vcs.jpg" alt="Grand Theft Auto: Vice City Stories" width="100%"><br>
<b>Grand Theft Auto: Vice City Stories</b><br>
<sub>Gameplay</sub>
</td>
</tr>
<tr>
<td align="center" valign="top" width="50%">
<img src="screenshots/flatout2.jpg" alt="FlatOut 2" width="100%"><br>
<b>FlatOut 2</b><br>
<sub>Largada da corrida</sub>
</td>
<td align="center" valign="top" width="50%">
<img src="screenshots/boku2.jpg" alt="Boku no Natsuyasumi 2" width="100%"><br>
<b>Boku no Natsuyasumi 2</b><br>
<sub>Gameplay da demo (gerado sem código específico do jogo)</sub>
</td>
</tr>
<tr>
<td align="center" valign="top" width="50%">
<img src="screenshots/gta-lcs.jpg" alt="Grand Theft Auto: Liberty City Stories" width="100%"><br>
<b>Grand Theft Auto: Liberty City Stories</b><br>
<sub>A cidade atrás da tela de título (gerado sem correções específicas do jogo)</sub>
</td>
<td align="center" valign="top" width="50%">
<img src="screenshots/sopranos.jpg" alt="The Sopranos: Road to Respect" width="100%"><br>
<b>The Sopranos: Road to Respect</b><br>
<sub>Menu principal</sub>
</td>
</tr>
<tr>
<td align="center" colspan="2">
<sub>A captura de tela de Ben 10: Alien Force está a caminho. Gran Turismo 4 e MotorStorm: Arctic Edge ainda não têm imagem.</sub>
</td>
</tr>
</table>

## Mais

Diferenças em relação ao upstream e como compilar: [DEVELOPING.md](DEVELOPING.md).

A documentação do projeto original está no [wiki](https://github.com/ran-j/PS2Recomp/wiki) dele.
