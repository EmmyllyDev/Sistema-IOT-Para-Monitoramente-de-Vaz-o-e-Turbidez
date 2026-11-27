"""
Consumo de coagulante pela regra operacional da ETA Júlio Campos.

    M = D × Q / 1000

    M  consumo de sulfato de alumínio (kg/h)
    D  dose ótima obtida no ensaio de jarros (mg/L)
    Q  vazão da ETA (m³/h)

mg/L é o mesmo que g/m³; g/m³ × m³/h = g/h; ÷ 1000 = kg/h.
A vazão chega em L/s (sensor na calha Parshall): × 3,6 vira m³/h.
"""
from datetime import timedelta

from django.utils import timezone

# Depois disso o jar test é considerado antigo e o sistema pede outro.
VALIDADE_JAR_TEST_H = 24


def consumo_kg_h(dose_mgl, vazao_ls):
    """M = D × Q / 1000, com Q convertido de L/s para m³/h."""
    if dose_mgl is None or vazao_ls is None:
        return None
    vazao_m3h = vazao_ls * 3.6
    return dose_mgl * vazao_m3h / 1000


def _agora():
    agora = timezone.now()
    return timezone.make_naive(agora) if timezone.is_aware(agora) else agora


def fonte_vazao(leitura=None):
    """Leitura que fornece Q: a própria, se tiver vazão, ou a última do sensor."""
    from .models import LeituraSensor

    if leitura is not None and leitura.vazao_ls is not None:
        return leitura
    return (LeituraSensor.objects.exclude(horario=None).exclude(vazao_ls=None)
            .order_by('-horario').first())


def calcular(leitura=None):
    """Junta o jar test e a vazão mais recentes e calcula o consumo.

    Usa os valores da própria leitura quando ela os tem; senão, os últimos
    registrados. Devolve None se não houver jar test.
    """
    from .models import LeituraSensor

    base = LeituraSensor.objects.exclude(horario=None).order_by('-horario')

    if leitura is not None and leitura.dose_otima_mgl is not None:
        jar = leitura
    else:
        jar = base.exclude(dose_otima_mgl=None).first()
    if jar is None:
        return None

    fonte_q = fonte_vazao(leitura)
    vazao_ls = fonte_q.vazao_ls if fonte_q else None
    m = consumo_kg_h(jar.dose_otima_mgl, vazao_ls)

    idade = _agora() - jar.horario if jar.horario else None
    antigo = bool(idade and idade > timedelta(hours=VALIDADE_JAR_TEST_H))

    return {
        'dose_mgl': jar.dose_otima_mgl,
        'ph_otimo': jar.ph_otimo,
        'jar_quando': jar.horario,
        'jar_antigo': antigo,
        'vazao_ls': vazao_ls,
        'vazao_m3h': round(vazao_ls * 3.6, 1) if vazao_ls is not None else None,
        'vazao_quando': fonte_q.horario if fonte_q else None,
        'consumo_kg_h': round(m, 1) if m is not None else None,
    }
