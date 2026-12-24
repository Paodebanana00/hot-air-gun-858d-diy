#include "ch.h"
#include "station_control.h"
#include "module/pid/pid.h"

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

/* =========================================================
 * CONFIGURACAO
 * ========================================================= */

#define FAN_PWM_OFF                     0U
#define FAN_PWM_MAX                     4095U
#define FAN_PWM_MIN_AQUECIMENTO         1200U
#define REMOTE_SETPOINT_RELEASE_DELTA_C  50
#define REMOTE_FAN_RELEASE_DELTA         100U

/* Temperaturas configuraveis em graus Celsius */
#define TEMP_RESFRIADO_C                50
#define TEMP_DIFERENCA_RELIGAR_CENTI    2500
#define TEMP_SETPOINT_MIN_C              0
#define TEMP_SETPOINT_MAX_C            500

/* Conversao para centesimos de grau Celsius */
#define TEMP_RESFRIADO_CENTI \
    (TEMP_RESFRIADO_C * 100)

#define SETPOINT_MIN_C                  TEMP_SETPOINT_MIN_C
#define SETPOINT_MAX_C                  TEMP_SETPOINT_MAX_C

/* Parametros do PID */
#define PID_KP                          1.2f
#define PID_KI                          0.08f
#define PID_KD                          1.5f

#define PID_MAX_OUTPUT                  100.0f


#define PID_MAX_SAMPLE_AGE_MS  750U


#define PID_MAX_DT_SECONDS     0.75f

/* =========================================================
 * ESTADO INTERNO
 * ========================================================= */

static station_state_t estado_atual = ESTADO_DESLIGADO;

static pid_controller_t termostato;
static bool pid_inicializado = false;

static bool desligamento_solicitado = false;
static bool parada_remota_em_andamento = false;
static bool desligamento_remoto_concluido = false;
static bool soprador_resfriado = false;

/* Controle PID */
static uint32_t ultima_sequence_pid = 0U;
static systime_t ultimo_timestamp_pid = 0U;

static bool primeira_amostra_pid = true;
static bool amostra_expirada = false;

static int ultima_saida_pid = 0;

/* Controle remoto */
extern volatile uint32_t remote_setpoint_control_active;
extern volatile uint32_t remote_fan_control_active;
extern volatile int32_t remote_setpoint;
extern volatile uint32_t remote_fan_speed;
extern volatile uint32_t remote_stop_sequence;

static uint32_t ultima_remote_stop_sequence = 0U;

static inline void remote_memory_barrier(void)
{
    __asm volatile("dmb" ::: "memory");
}

static bool remote_setpoint_tracking = false;
static bool remote_fan_tracking = false;
static int32_t setpoint_pot_baseline = 0;
static uint32_t fan_pot_baseline = 0U;

/* =========================================================
 * FUNCOES AUXILIARES
 * ========================================================= */

static int32_t limitar_setpoint(int32_t valor)
{
    if (valor < SETPOINT_MIN_C) {
        return SETPOINT_MIN_C;
    }

    if (valor > SETPOINT_MAX_C) {
        return SETPOINT_MAX_C;
    }

    return valor;
}

static uint32_t limitar_fan(uint32_t valor)
{
    return (valor > FAN_PWM_MAX) ? FAN_PWM_MAX : valor;
}

static uint32_t limitar_fan_operacao(uint32_t valor)
{
    valor = limitar_fan(valor);

    if (valor < FAN_PWM_MIN_AQUECIMENTO) {
        valor = FAN_PWM_MIN_AQUECIMENTO;
    }

    return valor;
}


static bool amostra_termopar_recente(
    const core0_state_t *hardware)
{
    if (hardware->thermocouple_sequence == 0U) {
        return false;
    }

    const systime_t agora = chVTGetSystemTimeX();

    const systime_t idade =
        agora - hardware->thermocouple_timestamp;

    return chTimeI2MS(idade) <= PID_MAX_SAMPLE_AGE_MS;
}

static bool sensor_seguro(const core0_state_t *hardware)
{
    return hardware->temperature_valid &&
           hardware->hardware_faults == 0U &&
           amostra_termopar_recente(hardware);
}

static bool temperatura_resfriada(const core0_state_t *hardware)
{
    static bool ja_resfriou = false;

    if (!sensor_seguro(hardware)) {
        ja_resfriou = false;
        return false;
    }

    if (ja_resfriou) {
        if (hardware->temperature_centi >= (TEMP_RESFRIADO_CENTI + TEMP_DIFERENCA_RELIGAR_CENTI)) {
            ja_resfriou = false;
        }
    } else {
        if (hardware->temperature_centi <= TEMP_RESFRIADO_CENTI) {
            ja_resfriou = true;
        }
    }

    return ja_resfriou;
}

static void zerar_pid(void)
{
    if (!pid_inicializado) {
        pid_init(
            &termostato,
            PID_KP,
            PID_KI,
            PID_KD,
            0.0f,
            (float)SETPOINT_MAX_C
        );

        pid_inicializado = true;
    } else {
        pid_reset(&termostato);
    }

    primeira_amostra_pid = true;
    amostra_expirada = false;

    ultima_sequence_pid = 0U;
    ultimo_timestamp_pid = 0U;

    ultima_saida_pid = 0;
}


static int atualizar_pid(
    float temperatura,
    uint32_t sequence,
    systime_t timestamp
)
{
    const systime_t agora = chVTGetSystemTimeX();


    const systime_t idade = agora - timestamp;

    if (chTimeI2MS(idade) > PID_MAX_SAMPLE_AGE_MS) {

        if (!amostra_expirada) {
            pid_reset(&termostato);

            primeira_amostra_pid = true;
            ultima_saida_pid = 0;

            amostra_expirada = true;
        }

        return 0;
    }

    amostra_expirada = false;


    if (!primeira_amostra_pid &&
        sequence == ultima_sequence_pid) {

        return ultima_saida_pid;
    }


    if (primeira_amostra_pid) {

        ultima_sequence_pid = sequence;
        ultimo_timestamp_pid = timestamp;

        primeira_amostra_pid = false;

        ultima_saida_pid = 0;

        return 0;
    }


    const systime_t elapsed =
        timestamp - ultimo_timestamp_pid;

    const float dt =
        (float)chTimeI2US(elapsed) / 1000000.0f;


    ultima_sequence_pid = sequence;
    ultimo_timestamp_pid = timestamp;

    if (dt <= 0.0f || dt > PID_MAX_DT_SECONDS) {

        pid_reset(&termostato);

        ultima_saida_pid = 0;

        return 0;
    }

    int output = pid_compute(
        &termostato,
        temperatura,
        dt,
        PID_MAX_OUTPUT
    );

    if (output < 0) {
        output = 0;
    } else if (output > 100) {
        output = 100;
    }

    ultima_saida_pid = output;

    return output;
}

static void definir_saidas_seguras(core1_commands_t *commands)
{
    commands->triac_power_command = 0U;
    commands->fan_pwm_command = FAN_PWM_MAX;
    commands->shutdown_requested = false;
}

static void atualizar_controle_local(const core0_state_t *hardware)
{
    remote_memory_barrier();
    bool setpoint_remoto = (remote_setpoint_control_active != 0U);

    if (setpoint_remoto) {
        if (!remote_setpoint_tracking) {
            setpoint_pot_baseline = hardware->temperature_setpoint;
            remote_setpoint_tracking = true;
        } else {
            int32_t diferenca =
                (int32_t)hardware->temperature_setpoint - setpoint_pot_baseline;

            if (diferenca < 0) {
                diferenca = -diferenca;
            }

            if (diferenca >= REMOTE_SETPOINT_RELEASE_DELTA_C) {
                remote_setpoint_control_active = 0U;
                remote_memory_barrier();
                remote_setpoint_tracking = false;
            }
        }
    } else {
        remote_setpoint_tracking = false;
    }

    remote_memory_barrier();
    bool fan_remoto = (remote_fan_control_active != 0U);

    if (fan_remoto) {
        if (!remote_fan_tracking) {
            fan_pot_baseline = hardware->fan_pot_raw;
            remote_fan_tracking = true;
        } else {
            uint32_t diferenca =
                (hardware->fan_pot_raw >= fan_pot_baseline)
                ? (hardware->fan_pot_raw - fan_pot_baseline)
                : (fan_pot_baseline - hardware->fan_pot_raw);

            if (diferenca >= REMOTE_FAN_RELEASE_DELTA) {
                remote_fan_control_active = 0U;
                remote_memory_barrier();
                remote_fan_tracking = false;
            }
        }
    } else {
        remote_fan_tracking = false;
    }
}

/* =========================================================
 * CONTROLE PRINCIPAL
 * ========================================================= */

void station_control_process(
    const core0_state_t *hardware,
    core1_commands_t *commands
)
{
    if (hardware == NULL || commands == NULL) {
        return;
    }

    if (!pid_inicializado) {
        zerar_pid();
    }

    commands->triac_power_command = 0U;
    commands->fan_pwm_command = FAN_PWM_OFF;
    commands->shutdown_requested = false;

    const bool interruptor_ligado =
        (hardware->button_state_1 != 0U);

    const bool soprador_na_base =
        (hardware->button_state_2 != 0U);

    const bool sensor_ok =
        sensor_seguro(hardware);

    const bool frio_o_suficiente =
        temperatura_resfriada(hardware);

    /* =====================================================
     * 1. PARADA REMOTA
     * ===================================================== */

    remote_memory_barrier();
    uint32_t stop_sequence = remote_stop_sequence;
    remote_memory_barrier();

    if (stop_sequence != ultima_remote_stop_sequence) {
        ultima_remote_stop_sequence = stop_sequence;
        remote_setpoint_control_active = 0U;
        remote_fan_control_active = 0U;
        remote_setpoint = 0;
        remote_fan_speed = FAN_PWM_MAX;
        remote_memory_barrier();
        remote_setpoint_tracking = false;
        remote_fan_tracking = false;

        parada_remota_em_andamento = true;
        desligamento_remoto_concluido = false;
        desligamento_solicitado = true;

        estado_atual = ESTADO_RESFRIAMENTO_SEGURO;

        zerar_pid();
    }

    if (parada_remota_em_andamento) {
        commands->triac_power_command = 0U;
        commands->fan_pwm_command = FAN_PWM_MAX;
        commands->shutdown_requested = false;

        /*
         * A parada remota so termina quando a temperatura
         * estiver segura e o sensor for confiavel.
         */
        if (!frio_o_suficiente) {
            return;
        }

        commands->fan_pwm_command = FAN_PWM_OFF;
        commands->shutdown_requested = true;

        parada_remota_em_andamento = false;
        desligamento_remoto_concluido = true;
        desligamento_solicitado = false;

        estado_atual = ESTADO_DESLIGADO;

        zerar_pid();

        return;
    }

    if (desligamento_remoto_concluido) {
        commands->triac_power_command = 0U;

        commands->fan_pwm_command = frio_o_suficiente
            ? FAN_PWM_OFF
            : FAN_PWM_MAX;

        commands->shutdown_requested = true;

        if (!interruptor_ligado) {
            desligamento_remoto_concluido = false;
        }

        return;
    }

    /* =====================================================
     * 2. FALHA DE SENSOR OU HARDWARE
     * ===================================================== */

    if (!sensor_ok) {
        definir_saidas_seguras(commands);
        zerar_pid();
        return;
    }

    /* =====================================================
     * 3. SELECAO DOS COMANDOS LOCAL OU REMOTO
     * ===================================================== */

    atualizar_controle_local(hardware);

    remote_memory_barrier();
    const bool setpoint_remoto = (remote_setpoint_control_active != 0U);
    const int32_t setpoint_remoto_valor = remote_setpoint;
    const bool fan_remoto = (remote_fan_control_active != 0U);
    const uint32_t fan_remoto_valor = remote_fan_speed;
    remote_memory_barrier();

    const int32_t setpoint_final = setpoint_remoto
        ? limitar_setpoint(setpoint_remoto_valor)
        : limitar_setpoint(hardware->temperature_setpoint);


    /* Publica o alvo efetivo para o Core 0, LCD e telemetria. */
    
    commands->target_temperature_centi = setpoint_final * 100;

    const uint32_t fan_final = fan_remoto
        ? limitar_fan(fan_remoto_valor)
        : limitar_fan(hardware->fan_pot_raw);

    const float temperatura =
        (float)hardware->temperature_centi / 100.0f;

    pid_set_target(&termostato, (float)setpoint_final);

    /* =====================================================
     * 4. TRANSICOES DA MAQUINA DE ESTADOS
     * ===================================================== */

    if (!interruptor_ligado) {

        desligamento_solicitado = true;

        if (frio_o_suficiente) {
            estado_atual = ESTADO_DESLIGADO;
        } else {
            estado_atual = ESTADO_RESFRIAMENTO_SEGURO;
        }

    } else {

        desligamento_solicitado = false;

        switch (estado_atual) {
            case ESTADO_DESLIGADO:

            case ESTADO_RESFRIAMENTO_SEGURO:

                if (soprador_na_base) {
                    estado_atual = ESTADO_LIGADO_NA_BASE;
                } else {
                    estado_atual = ESTADO_EM_OPERACAO;
                    zerar_pid();
                }

                break;

            case ESTADO_LIGADO_NA_BASE:

                if (!soprador_na_base) {
                    estado_atual = ESTADO_EM_OPERACAO;
                    zerar_pid();
                }

                break;

            case ESTADO_EM_OPERACAO:

                if (soprador_na_base) {
                    estado_atual = ESTADO_LIGADO_NA_BASE;
                    zerar_pid();
                }

                break;

            default:

                /*
                 * Estado inesperado: nao liberar aquecimento
                 * sem reinicializar o controlador.
                 */
                estado_atual = ESTADO_EM_OPERACAO;
                zerar_pid();

                break;
        }
    }

    /* =====================================================
     * 5. SAIDAS POR ESTADO
     * ===================================================== */

    switch (estado_atual) {
        case ESTADO_DESLIGADO:

            commands->triac_power_command = 0U;

            commands->fan_pwm_command = frio_o_suficiente
                ? FAN_PWM_OFF
                : FAN_PWM_MAX;

            commands->shutdown_requested = frio_o_suficiente;

            break;

        case ESTADO_LIGADO_NA_BASE:

            commands->triac_power_command = 0U;
            commands->shutdown_requested = false;

            commands->fan_pwm_command = frio_o_suficiente
                ? FAN_PWM_OFF
                : FAN_PWM_MAX;

            break;

        case ESTADO_EM_OPERACAO: {
            commands->shutdown_requested = false;

            commands->fan_pwm_command =
                limitar_fan_operacao(fan_final);

            /*
             * Controle PID da resistencia.
             * Entrada: temperatura em graus Celsius.
             * Saida: potencia de aquecimento de 0 a 100%..
             */
            const int output = atualizar_pid(
                temperatura,
                hardware->thermocouple_sequence,
                hardware->thermocouple_timestamp
            );

            commands->triac_power_command = (uint32_t)output;

            break;
        }

        case ESTADO_RESFRIAMENTO_SEGURO:

            /*
             * Este estado so permanece ativo enquanto
             * o interruptor estiver desligado.
             */
            commands->triac_power_command = 0U;
            commands->fan_pwm_command = FAN_PWM_MAX;
            commands->shutdown_requested = false;

            break;

        default:

            commands->triac_power_command = 0U;
            commands->fan_pwm_command = FAN_PWM_MAX;
            commands->shutdown_requested = false;

            break;
    }

    /* =====================================================
     * 6. PROTECAO FINAL
     * ===================================================== */

    if (!sensor_seguro(hardware)) {
        definir_saidas_seguras(commands);
        zerar_pid();
        return;
    }


    if (!interruptor_ligado) {
        commands->triac_power_command = 0U;

        if (!frio_o_suficiente) {
            commands->fan_pwm_command = FAN_PWM_MAX;
            commands->shutdown_requested = false;
        } else {
            commands->fan_pwm_command = FAN_PWM_OFF;
            commands->shutdown_requested = true;
        }
    }
}
