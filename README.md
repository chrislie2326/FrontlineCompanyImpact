# Frontline Company Impact

**Project Documentation**

**Course**: CSMC312.ZC31Am | Principles of Operating Systems

**Team Members**:
- Boholst, Christian Denvhic V.
- Paronda, Mark Eddie M.
- Sanao, Lanz Wade Q.
- Romanca, Jose Maria G.

**Submission Date**: 12/01/2026

## 1. Project Overview

### 1.1 Game Description

Frontline Company Impact is a terminal-based, two-player, turn-based role-playing combat game written in C. It features three playable factions inspired by Genshin Impact, Girls' Frontline, and Limbus Company. Each faction has distinct team sizes, character acquisition methods, abilities, and combat mechanics. Players compete over a local area network (LAN) using TCP sockets.

During combat, a player may select Attack, Defend, or Ability. Basic attacks and defensive actions depend on a pseudo-random coin check, whereas abilities apply their predefined effects without a separate coin check. The game combines chance with strategic decisions concerning team composition, targeting, and ability timing.

### 1.2 Game Objective

The objective is to defeat all opposing units while keeping at least one friendly unit alive. Players must manage their faction-specific mechanics, select appropriate targets, and use limited abilities strategically. From an operating systems perspective, the project demonstrates communication between independent processes through sockets, synchronous input handling, terminal control, and resource management.

### 1.3 General Game Mechanics

Every unit starts with 1,000 health points (HP). Units with zero HP are defeated and cannot perform actions or be revived by healing abilities.

**Coin toss and combat checks.** Before battle, each player secretly chooses heads or tails. The host generates a coin result and compares both selections. If exactly one player guesses correctly, that player takes the first turn; otherwise, both players choose again and a new toss is performed. During combat, the acting player selects a coin side for an Attack or Defend action, and the host generates the result. A matching selection makes the action successful. The host uses pseudo-random values from `rand()` for these checks.

**Attack.** A successful coin match permits the faction's basic attack to inflict damage on valid targets, subject to defense and faction-specific rules. A failed check causes the attack to miss.

**Defend.** A successful coin match activates team-wide protection against incoming basic attack and damaging ability hits. The protection lasts until the beginning of that player's next turn. A failed defense does not activate protection. Attack and Defend normally conclude the player's turn.

**Abilities.** Each living unit has a character-specific ability that may be used once per match. Using an ability does not normally end the turn, allowing additional available abilities or an Attack or Defend action afterward. If an ability leaves no currently targetable enemy, the turn ends. Abilities are classified into three types:

| Ability type | Effect |
|---|---|
| Attack All | Damages all living opposing units; against Genshin Impact, only the on-field character is targeted. Successful defense can block this damage. |
| Attack Buff | Adds a fixed amount of damage to basic attacks for a specified number of the owner's turns. The casting turn counts toward the duration. A new buff replaces the existing buff and refreshes its duration. |
| Heal All | Restores HP to living friendly units, up to 1,000 HP per unit. Defeated units are not revived. |

### 1.4 Faction-Specific Mechanics

**Girls' Frontline (GFL).** The player builds a squad of five T-Dolls. For each squad slot, the player selects one of six classes and randomly obtains a character from that class, rerolling duplicate characters. Each class has a distinct base damage and ammunition capacity.

| Class | Base damage | Ammunition capacity |
|---|---:|---:|
| Pistol | 100 | 2 |
| SMG | 150 | 4 |
| AR | 200 | 5 |
| MG | 250 | 3 |
| Rifle | 300 | 3 |
| Shotgun | 350 | 3 |

Living T-Dolls with ammunition attack automatically during the team's Attack action. A single coin check applies to the entire attack. Each shot consumes one ammunition unit, even if it misses. A T-Doll with no ammunition reloads instead of firing during that Attack action. Against another GFL team, the attacker prioritizes an opposing living unit of the same class; otherwise, it targets the first living enemy. Against Genshin Impact, the on-field character is the only valid target. Attacks stop when no valid target remains.

**Genshin Impact (GI).** The player builds a party of four characters by selecting a role for each slot and obtaining a random character from that role. Each role has four possible characters, with initial pull weights of 40%, 30%, 20%, and 10%. Duplicate characters are rerolled; therefore, the effective probabilities depend on previous pulls.

| Role | Base damage |
|---|---:|
| DPS | 200 |
| Sub-DPS | 150 |
| Support | 100 |
| Sustain | 100 |

Only one character is on the field at a time and can receive enemy damage. The player chooses an opening character before the initial coin toss and selects a living on-field character on subsequent turns; the opening selection is retained for the first turn if still alive. The active character's basic attack targets all living enemies, except against another GI team, where only the opposing active character is targeted. Any living teammate with an unused ability may cast it, including characters that are not on the field. If the on-field character is defeated, opposing attacks cease until the GI player selects another living character on their turn.

**Limbus Company (LC).** The player manually selects seven unique Sinners from a pool of twelve. Each Sinner has a base attack damage of 150. During an Attack action, the team shares a single coin check. On success, the player selects a valid target for each eligible Sinner; against GI the target is locked to the active character. Defeated or staggered Sinners cannot perform basic attacks. On a failed check, no target selection is required.

Stagger is a status effect applied to LC units only. A living Sinner becomes staggered when a damaging hit reduces its HP from above 500 to 500 or below without defeating it. While staggered, it receives 50% additional damage from unblocked damaging hits and skips its basic attack. Stagger is cleared at the end of the affected player's next completed turn, regardless of whether the player attacks or defends. The reviewed implementation does not prevent a living staggered unit from casting an unused ability.
## 2. System Architecture

### 2.1 Client-Server Model

The game implements a server-authoritative client-server architecture involving two computers and two instances of the same executable. One instance operates in host mode and serves as both the server process and Player 1's local game interface. The other operates in join mode and serves as the client process and Player 2's interface. There is no separate dedicated server or second remote client.

The host establishes a listening TCP socket on a specified port and accepts one incoming connection. Once the connection is established, the host closes the listening socket and retains the connected socket for the duration of the match. The client connects using the host's IPv4 address and the same port number.

The host is responsible for maintaining both players' teams, HP, ammunition, ability availability, status effects, turn order, damage calculations, and winner determination. The client displays messages and formatted battlefield snapshots generated by the host and returns the player's choices when requested. It does not independently execute the match's combat logic or maintain an authoritative copy of the game state.

![Server-authoritative client-server architecture](images/figure-01-architecture.png)
*Figure 1: Single-host, single-client system architecture.*


### 2.2 Functional Components

| Component | Representative functions | Responsibility |
|---|---|---|
| Socket infrastructure | `create_server()`, `join_server()`, `send_bytes()`, `recv_bytes()`, `send_packet()`, `recv_packet()` | Establishes the connection and transfers framed messages. |
| Game orchestration | `host_game()`, `client_game()`, `coinTossForFirst()` | Controls match progression on the host and handles incoming messages on the client. |
| Input management | `readNumber()`, `readCoinSide()`, `local_choice()`, `hidden_side()` | Routes and validates choices, including hidden coin selections. |
| Combat mechanics | `turn()`, `turnGI()`, `attackGFL()`, `attackGI()`, `attackLC()`, `hit()`, `castAbility()` | Resolves faction actions, damage, and abilities on the host. |
| Output and terminal interface | `mirrored_printf()`, `terminal_text()`, `publish_dashboard()`, `receive_dashboard()`, `draw_dashboard()` | Mirrors game output and renders the battlefield on both terminals. |

### 2.3 Game State Representation

The host stores both participants in an array of two `Player` structures. Each player contains a fixed-size array of `Unit` structures and fields representing faction, team size, defense, attack buffs, and the active character where applicable. Each unit stores its name, HP, ammunition, class or role, ability-use flag, and Stagger flag. The client receives formatted output rather than the raw structures. This centralization avoids requiring two independently simulated game states to be synchronized.

## 3. Implementation Discussion

### 3.1 Inter-Process Communication (Sockets)

The program uses POSIX IPv4 stream sockets (`AF_INET`, `SOCK_STREAM`) to communicate over TCP between two independent processes. TCP provides an ordered, reliable byte stream while the connection remains operational. The application implements its own message framing because TCP does not preserve application message boundaries.

| Host-side operation | Purpose |
|---|---|
| `socket()` | Creates the listening socket and returns a socket file descriptor. |
| `setsockopt()` with `SO_REUSEADDR` | Requests address reuse, which can help when restarting the host. |
| `bind()` | Associates the listening socket with the configured port and local IPv4 interfaces (`INADDR_ANY`). |
| `listen()` | Marks the socket as passive, with a backlog argument of one. |
| `accept()` | Waits for an incoming connection and returns a separate connected socket descriptor. |
| `close()` | Releases the listening socket after acceptance; releases the connected socket at termination. |

| Client-side operation | Purpose |
|---|---|
| `socket()` | Creates the client's TCP socket. |
| `inet_pton()` | Converts the host's dotted-decimal IPv4 address into binary network representation. |
| `connect()` | Establishes the connection with the specified host address and port. |
| `close()` | Releases the connected socket at termination. |

Both peers use `send()` and `recv()` for data transfer through the connected socket. `send_bytes()` and `recv_bytes()` repeat these calls until the requested number of bytes has been transferred, retrying interruptions reported as `EINTR`. A zero or unsuccessful transfer, other than a retriable interruption, is treated as a failure. The `htons()` function converts port numbers to network byte order.

![Socket lifecycle](images/figure-02-socket-lifecycle.png)
*Figure 2: Socket establishment and termination sequence diagram.*

### 3.2 Application-Layer Message Protocol

A framed application message, referred to as a packet in the source code, consists of a one-byte type identifier, a four-byte unsigned payload length in network byte order, and the payload itself. The header is five bytes long and the payload is limited to 4,095 bytes. A terminating null character is not transmitted; the receiver adds it locally after reading the specified payload length. `htonl()` and `ntohl()` convert the payload length between host and network byte order.

![Custom application-layer message format](images/figure-03-message-format.png)
*Figure 3: Application-layer message layout.*

| Type | Direction | Purpose |
|---|---|---|
| `T` | Host to client | Text output and combat-log messages. |
| `D` | Host to client | Formatted battlefield dashboard snapshot, including status and HP. |
| `Q` | Host to client | Numeric input request containing minimum, maximum, and prompt text. |
| `H` | Host to client | Hidden heads-or-tails selection request. |
| `N` | Client to host | Numeric response to a `Q` or `H` request. |
| `E` | Host to client | Match-completion notification. |

`send_packet()` writes the header and payload using `send_bytes()`. `recv_packet()` reconstructs the frame using `recv_bytes()`, validates its length against the receive buffer and protocol limit, and returns the message type. The client dispatches received messages according to their type.

### 3.3 Concurrency and Synchronization

The application does not implement application-level multithreading or multiprocessing through `pthread_create()` or `fork()`. The host and client are separate running processes scheduled by their respective operating systems. Each instance follows a synchronous, single-threaded execution model using blocking socket I/O and terminal input.

The host's `active_player` variable identifies whose input is currently required: index 0 identifies the local host player and index 1 identifies the remote client player. When local input is needed, the host reads from its terminal. When remote input is needed, it sends a request and waits for the client's response before continuing. The client waits for messages and reads local input only when requested by the host.

This request-response synchronization is appropriate for turn-based gameplay because only the player whose input is required must act at a given time. It simplifies game-state management and eliminates the need to coordinate multiple threads accessing the same state. However, an unresponsive player can stall the match, and the implementation does not support concurrent matches or automatic reconnection.

![Local and Remote Input Routing](images/figure-04-input-routing.png)
*Figure 4: Local-versus-remote input routing flowchart*
### 3.4 Terminal User Interface and Input Management

The game uses a terminal-based interface built with standard C input/output, ANSI escape sequences, and POSIX terminal facilities. The host's `mirrored_printf()` formats game messages, renders them locally and sends corresponding `T` messages to the client. The host also generates dashboard snapshots through `publish_dashboard()`, displays them locally and transmits them as `D` messages.

Each terminal renders the battlefield, including HP bars, ammunition, faction status, ability availability, current turn and recent combat messages. The renderer uses `ioctl()` with `TIOCGWINSZ` to query terminal dimensions and `isatty()` to check whether the output is a terminal. It adjusts the display for available space and redraws at decision boundaries rather than during input.

Numeric inputs are read using `fgets()` and validated against the requested range. For hidden initial coin selections, `hidden_side()` uses `tcgetattr()` and `tcsetattr()` to temporarily disable terminal echo when supported and restores the original settings after input. This conceals a choice from the local display, but does not encrypt messages sent over the network.

### 3.5 Error Handling and Resource Management

The program validates its command-line mode and port number before establishing a connection. Failed connection setup is reported through `perror()`. Network transfer routines detect failed reads and writes, and the program ignores `SIGPIPE` so that a write to a disconnected socket can be handled through its return value rather than immediate termination by that signal.

The host's `connection_lost()` routine reports an ended connection or input failure, closes the connected socket when available and exits with an error status. The client exits its message-processing loop on invalid or failed messages or ended input. Under normal completion, both instances close their connected sockets and return to the operating system. The implementation is intended for a trusted LAN; it does not provide encryption, authentication, reconnection, or timeout-based recovery.

## 4. Execution Flow

### 4.1 Startup and Connection Establishment

Both instances begin in `main()`, which validates the command-line arguments and port, determines whether host or join mode was selected, and configures `SIGPIPE` handling. Host mode invokes `create_server()` and waits for a connection. Join mode invokes `join_server()` and attempts to connect. After successful establishment, `main()` passes the connected socket descriptor to `host_game()` or `client_game()` according to the selected mode.

### 4.2 Game Initialization

The host initializes the random number generator and creates two `Player` structures. It requests faction selections and team construction from each participant. Any GI player selects their opening active character. The initial coin toss then determines who takes the first turn.

### 4.3 Host Game Loop

At the start of each iteration, the host checks whether both players still have living units. It sets `active_player` to the current player and selects the corresponding attacker and defender. It then dispatches to `turnGI()` for a GI player or `turn()` for the other factions. Input is obtained locally or remotely according to `active_player`, and the host processes actions and updates its game state. Ability actions may repeat within the same turn; an Attack or Defend action normally ends the turn. The host updates buff and Stagger durations and alternates the current player with `cur = 1 - cur`. The loop continues until one player's team is defeated.


![Host Game Loop](images/figure-05-host-loop.png)
*Figure 5: Host game loop flowchart.*
### 4.4 Client Message Loop

The client repeatedly calls `recv_packet()` and processes each received message. `T` messages are displayed or appended to the combat log, `D` messages update the battlefield dashboard, and `Q` or `H` messages request user input. The client sends an `N` response for valid choices and resumes waiting for messages. Upon receipt of `E`, the client displays the completion state and returns normally. Unknown messages or communication/input failures terminate the client loop with an error.
### 4.5 Match Termination

Once one participant has no living units, the host announces the winner, publishes the final dashboard, and sends an `E` message. The host and client then return from their respective game functions. Each instance closes its connected socket in `main()` and terminates. A premature connection loss instead follows the error-handling path described in Section 3.5.

## 5. Compilation and Usage Instructions

### 5.1 Prerequisites

- Linux or a compatible POSIX environment with the necessary socket and terminal interfaces.
- GCC or another compatible C compiler.
- A terminal supporting ANSI escape sequences for the full interface.
- Two computers with IP connectivity on the same LAN for the intended demonstration.

### 5.2 Compilation

Compile the same C source file on each computer.

```sh
gcc -std=c11 -Wall -Wextra [filename].c -o game
```

The program does not require the pthread library. The resulting executable supports both host and join modes.

### 5.3 Running the Game over a LAN

On Computer A, identify its LAN IPv4 address with `ip -4 addr`. Start the host using an available TCP port:

```sh
./game host 8080
```

On Computer B, connect to Computer A's actual LAN IPv4 address and the same port. The address below is an illustrative example only:

```sh
./game join 192.168.1.10 8080
```

The host must be listening before the client attempts to connect. If necessary, ensure that the host firewall permits incoming TCP connections on the chosen port and that the network allows communication between the two computers.

### 5.4 Local Testing

To test on a single computer, open two terminals. Start the host in the first terminal and join through the loopback address in the second:

```sh
# Terminal 1
./game host 8080
# Terminal 2
./game join 127.0.0.1 8080
```

Loopback testing verifies communication between processes on the same computer; it does not demonstrate connectivity between separate LAN devices.

![In-Game Screenshot 2](images/figure-07-gameplay.png)
![In-Game Screenshot 2](images/figure-08-gameplay.png)
## 6. References
- https://man7.org/linux/man-pages/
- https://man7.org/linux/man-pages/man2/ioctl.2.html
- https://gcc.gnu.org/onlinedocs/
- https://limbuscompany.wiki.gg/
- https://genshin-impact.fandom.com/wiki/Genshin_Impact_Wiki
- https://iopwiki.com/wiki/IOP_Wiki
- https://www.geeksforgeeks.org/c/tcp-server-client-implementation-in-c/
- https://medium.com/@shivambhadani_/understanding-tcp-and-building-our-own-tcp-server-in-c-language-8de9d9de78ef
- https://dev.to/kardelio/how-to-print-colours-in-the-terminal-4i1k
- https://medium.com/@vosarat1995/how-to-change-the-colors-of-your-terminal-output-15bf688eb435
- https://buildsoftwaresystems.com/post/advanced-ansi-text-formatting-terminal-colors/
- https://dev.to/ahmedmuneeb/enhancing-your-c-terminal-output-with-ansi-escape-codes-27fg
- https://gist.github.com/RabaDabaDoba/145049536f815903c79944599c6f952a

