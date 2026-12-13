# AutoStart.asi — GTA VI Vodka / ViceHook

Mod `.asi` para **ViceHook.dll** (`Xbox Series 1.0.2.1`) que confirma automaticamente o botão **"Iniciar"** (ao lado de *"Trocar Conta"*) logo ao abrir o jogo, sem precisar clicar manualmente.

## Instalação (Vodka / Larp / Darner)

1. Certifique-se de ter `ViceHook.dll` na pasta `mods` do seu runner (no Vodka: `%LOCALAPPDATA%\larp\mods`).
2. Copie [`dist/AutoStart.asi`](dist/AutoStart.asi) para a mesma pasta `mods`.
3. Inicie o jogo normalmente.

## Como funciona

- Ao iniciar o processo do jogo, o `AutoStart.asi` instala um hook leve na IAT do `XInputGetState` do host e localiza a janela principal do jogo.
- Após o atraso inicial (`initial_delay_ms`, padrão `2500 ms`), envia pulsos curtos de confirmação (`Botão A` do controle + tecla `Enter`) a cada `1100 ms`.
- Assim que o personagem do Modo História entra no mundo (`PLAYER::PLAYER_PED_ID()` / `IS_PLAYER_PLAYING(0)`), o mod encerra os pulsos imediatamente para o restante da sessão (consumo zero durante a gameplay).
- Se precisar pausar na tela inicial manualmente (para trocar conta, por exemplo), segure **`ESC`** com a janela do jogo em foco antes de confirmar.

## Configuração (`AutoStart.ini`)

Criado automaticamente ao lado do `AutoStart.asi` na primeira execução:

- `enabled=1` (`1` ativo, `0` desativado)
- `initial_delay_ms=2500` (espera antes do primeiro pulso)
- `pulse_interval_ms=1100` (intervalo entre pulsos na tela inicial)
- `max_wait_sec=90` (tempo máximo tentando antes de parar)
- `use_xinput_a=1` (confirma via botão A emulado na chamada XInput)
- `use_enter_key=1` (confirma via tecla `Enter`)
- `show_notification=1` (mostra notificação no canto quando entrar no jogo)

Os eventos e diagnósticos da sessão ficam registrados em `AutoStart.log`.

## Compilação

```bat
build.bat
```
