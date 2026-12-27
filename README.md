# Xbox Classic Controller Driver (Windows 10/11)

Driver nativo em **C++** (WinUSB + ViGEmBus) para utilizar controles de **Xbox Clássico** (todos os modelos oficiais Microsoft `VID_045E&PID_0202/0285/0287/0288/0289` e controles compatíveis via classe USB `0x58/0x42`) no Windows 10/11 como um controle **Xbox 360 (XInput)** nativo, com suporte a vibração (rumble), testador visual, ajuste de deadzone e remapeamento de botões — **sem precisar desativar a assinatura de drivers do Windows**.

## Recursos
- **`driver_setup.exe`**: Instalador gráfico único e offline (já embute o **ViGEmBus** e vincula o **WinUSB** automaticamente via `libwdi PKI`, sem precisar usar o Zadig, com seletor instantâneo Português/English).
- **`xbox_classic_driver.exe`**: Roda discretamente na bandeja do sistema (**systray**) com reconexão automática USB, menu para **Iniciar/Pausar**, **Testar Controle**, **Iniciar com o Windows**, **Sobre** e **Donate**.
- **`xbox_classic_tester.exe`**: Testador visual estilo `joy.cpl` com desenho do controle Xbox Clássico:
  - Acende todos os botões (`A`, `B`, `X`, `Y`, `White`, `Black`, `Start`, `Back`, `D-Pad`, `L3`, `R3`) e exibe leituras de `LT`/`RT` e analógicos.
  - Teste individual dos motores de vibração (esquerdo forte, direito leve e ambos).
  - Ajuste de **Deadzone (0% a 50%)** com visualização em tempo real do círculo de deadzone nos analógicos.
  - Remapeamento de botões salvo em `config.json`.

## Instalação (Usuário Final)
1. Baixe o `driver_setup.exe` na aba **Releases**.
2. Execute como Administrador, escolha a pasta de instalação e clique em **Instalar**.
3. Clique em **Finalizar** para iniciar o driver na bandeja do sistema.

## Como Compilar (Desenvolvedores)
1. Tenha o `w64devkit` (MinGW-w64 GCC) em `native/toolchain/w64devkit/`, `ViGEmClient` em `native/deps/ViGEmClient-master/`, `libwdi` em `native/deps/libwdi-1.5.1/` e `ViGEmBus_1.22.0_x64_x86_arm64.exe` em `tools/`.
2. Execute:
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\native\build.ps1
   ```

## Autor e Contato
- **Criado por:** Tales Aldighieri Moraes (com auxílio do Antigravity)
- **Contato:** aldighieri@ymail.com
- **Versão:** 1.3 (Dezembro 2026)

## Licenças
- Código próprio: [MIT License](LICENSE)
- Componentes de terceiros ([THIRD_PARTY_LICENSES.txt](THIRD_PARTY_LICENSES.txt)):
  - **ViGEmClient**: MIT License
  - **ViGEmBus**: BSD-3-Clause License
  - **libwdi**: GNU LGPL v3 (`licenses/COPYING-LGPL` e `licenses/COPYING`)
