package com.example.detectionexample.data.appsearch

import android.content.Context
import android.util.Log
import androidx.appsearch.app.AppSearchSession
import androidx.appsearch.app.EmbeddingVector
import androidx.appsearch.app.PutDocumentsRequest
import androidx.appsearch.app.RemoveByDocumentIdRequest
import androidx.appsearch.app.SearchSpec
import androidx.appsearch.app.SetSchemaRequest
import androidx.appsearch.localstorage.LocalStorage
import com.example.detectionexample.models.Person
import dagger.hilt.android.qualifiers.ApplicationContext
import kotlinx.coroutines.guava.await
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import java.io.Closeable
import javax.inject.Inject
import javax.inject.Singleton

data class AppSearchCosineMatch(
    val personId: String,
    val name: String,
    val similarity: Float,
    val cosineDistance: Float
)

/**
 * On-device vector similarity store backed by AndroidX AppSearch 1.1.0 Embedding Search
 * using [SearchSpec.EMBEDDING_SEARCH_METRIC_TYPE_COSINE].
 */
@Singleton
class PersonAppSearchStore @Inject constructor(
    @param:ApplicationContext private val context: Context
) : Closeable {

    private val sessionMutex = Mutex()

    @Volatile
    private var session: AppSearchSession? = null

    private suspend fun getOrCreateSession(): AppSearchSession? {
        session?.let { return it }
        return sessionMutex.withLock {
            session?.let { return@withLock it }
            runCatching {
                val created = LocalStorage.createSearchSessionAsync(
                    LocalStorage.SearchContext.Builder(context, DATABASE_NAME).build()
                ).await()
                val schemaRequest = SetSchemaRequest.Builder()
                    .addDocumentClasses(PersonAppSearchDocument::class.java)
                    .setForceOverride(true)
                    .build()
                created.setSchemaAsync(schemaRequest).await()
                session = created
                created
            }.onFailure { error ->
                Log.w(TAG, "AppSearch embedding session unavailable: ${error.message}")
            }.getOrNull()
        }
    }

    suspend fun indexPerson(person: Person) {
        if (person.embeddings.isEmpty()) return
        val activeSession = getOrCreateSession() ?: return
        runCatching {
            val doc = person.toDocument()
            val request = PutDocumentsRequest.Builder()
                .addDocuments(doc)
                .build()
            activeSession.putAsync(request).await()
        }.onFailure { error ->
            Log.w(TAG, "Failed to index person ${person.id} in AppSearch: ${error.message}")
        }
    }

    suspend fun indexPersons(persons: List<Person>) {
        val docs = persons.filter { it.embeddings.isNotEmpty() }.map { it.toDocument() }
        if (docs.isEmpty()) return
        val activeSession = getOrCreateSession() ?: return
        runCatching {
            val request = PutDocumentsRequest.Builder()
                .addDocuments(docs)
                .build()
            activeSession.putAsync(request).await()
        }.onFailure { error ->
            Log.w(TAG, "Failed to batch-index ${docs.size} persons in AppSearch: ${error.message}")
        }
    }

    suspend fun removePerson(personId: String) {
        val activeSession = getOrCreateSession() ?: return
        runCatching {
            val request = RemoveByDocumentIdRequest.Builder(PersonAppSearchDocument.NAMESPACE)
                .addIds(personId)
                .build()
            activeSession.removeAsync(request).await()
        }.onFailure { error ->
            Log.w(TAG, "Failed to remove person $personId from AppSearch: ${error.message}")
        }
    }

    suspend fun clearAll() {
        val activeSession = getOrCreateSession() ?: return
        runCatching {
            val spec = SearchSpec.Builder()
                .addFilterNamespaces(PersonAppSearchDocument.NAMESPACE)
                .addFilterDocumentClasses(PersonAppSearchDocument::class.java)
                .build()
            activeSession.removeAsync("", spec).await()
        }.onFailure { error ->
            Log.w(TAG, "Failed to clear AppSearch index: ${error.message}")
        }
    }

    /**
     * Queries AppSearch for the top-K registered faces ranked by cosine similarity.
     *
     * @param queryEmbedding L2-normalized or raw face embedding vector.
     * @param topK Maximum number of results to return.
     * @param maxCosineDistance Maximum cosine distance (`1 - cosineSimilarity`) to accept.
     * @return Matches ordered from highest similarity (lowest distance), or null if AppSearch is unavailable.
     */
    suspend fun searchByCosineSimilarity(
        queryEmbedding: FloatArray,
        topK: Int = 5,
        maxCosineDistance: Float = 1.0f
    ): List<AppSearchCosineMatch>? {
        if (queryEmbedding.isEmpty() || topK <= 0) return emptyList()
        val activeSession = getOrCreateSession() ?: return null
        val minSimilarity = (1.0 - maxCosineDistance.toDouble()).coerceIn(-1.0, 1.0)
        return runCatching {
            val spec = SearchSpec.Builder()
                .addFilterNamespaces(PersonAppSearchDocument.NAMESPACE)
                .addFilterDocumentClasses(PersonAppSearchDocument::class.java)
                .addEmbeddingParameters(
                    EmbeddingVector(queryEmbedding, PersonAppSearchDocument.MODEL_SIGNATURE)
                )
                .setDefaultEmbeddingSearchMetricType(SearchSpec.EMBEDDING_SEARCH_METRIC_TYPE_COSINE)
                .setListFilterQueryLanguageEnabled(true)
                .setRankingStrategy("sum(this.matchedSemanticScores(getEmbeddingParameter(0)))")
                .setRetrieveEmbeddingMatchInfos(true)
                .setResultCountPerPage(topK)
                .build()
            val query = "semanticSearch(getEmbeddingParameter(0), $minSimilarity)"
            val page = activeSession.search(query, spec).nextPageAsync.await()
            page.mapNotNull { result ->
                val similarity = result.matchInfos
                    .firstNotNullOfOrNull { it.embeddingMatch?.semanticScore?.toFloat() }
                    ?: result.rankingSignal.toFloat()
                val doc = result.genericDocument
                AppSearchCosineMatch(
                    personId = doc.id,
                    name = doc.getPropertyString("name") ?: "",
                    similarity = similarity,
                    cosineDistance = (1.0f - similarity).coerceAtLeast(0f)
                )
            }
        }.onFailure { error ->
            Log.w(TAG, "AppSearch cosine search failed: ${error.message}")
        }.getOrNull()
    }

    override fun close() {
        session?.close()
        session = null
    }

    private fun Person.toDocument(): PersonAppSearchDocument = PersonAppSearchDocument(
        namespace = PersonAppSearchDocument.NAMESPACE,
        id = id,
        name = name,
        score = score.toLong(),
        timeStamp = timeStamp,
        embedding = EmbeddingVector(embeddings, PersonAppSearchDocument.MODEL_SIGNATURE)
    )

    companion object {
        private const val TAG = "PersonAppSearchStore"
        private const val DATABASE_NAME = "face_recognition_appsearch"
    }
}
