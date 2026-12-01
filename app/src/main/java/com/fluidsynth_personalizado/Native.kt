package com.fluidsynth_personalizado

import java.nio.ByteBuffer

object Native {
    init { System.loadLibrary("sfmixer") }
    external fun init(taxa: Int): Boolean
    external fun carregar(caminho: String): Int
    external fun descarregar(id: Int)
    external fun presets(id: Int): Array<String>          // "banco:prog:nome"
    external fun definirCanal(canal: Int, fonte: Int, banco: Int, prog: Int)
    external fun ganho(g: Float)
    external fun reverb(ligado: Boolean, sala: Float, amort: Float, larg: Float, nivel: Float)
    external fun midi(dados: ByteArray, offset: Int, tamanho: Int)
    external fun renderizar(buf: ByteBuffer, frames: Int)
}
