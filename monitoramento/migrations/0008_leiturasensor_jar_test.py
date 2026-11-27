from django.db import migrations, models


class Migration(migrations.Migration):

    dependencies = [
        ('monitoramento', '0007_alter_leiturasensor_status_conformidade'),
    ]

    operations = [
        migrations.AddField(
            model_name='leiturasensor',
            name='dose_otima_mgl',
            field=models.FloatField(blank=True, null=True, verbose_name='Dose ótima do jar test (mg/L)'),
        ),
        migrations.AddField(
            model_name='leiturasensor',
            name='ph_otimo',
            field=models.FloatField(blank=True, null=True, verbose_name='pH ótimo de floculação'),
        ),
    ]
